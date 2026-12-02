// Recursive profile-directory notifications over FSEvents, the Darwin side
// of services_dexopt_watch.h. FSEvents watches recursively and reports
// per-file paths; the stream is armed before OpenProfileWatch returns, so
// events between Java's installed-generation snapshot and the first read
// are queued, as the Windows side queues its overlapped read. Overflow
// (MustScanSubDirs, dropped events, a moved root) answers with empty names,
// which Java reads as an explicit refresh.
#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "services_dexopt_watch.h"

namespace gesher::dexopt {
namespace {

std::string ToUtf8(const std::u16string& text) {
  std::string out;
  for (size_t i = 0; i < text.size(); i++) {
    uint32_t cp = text[i];
    if (cp >= 0xd800 && cp <= 0xdbff) {
      if (i + 1 < text.size() && text[i + 1] >= 0xdc00 && text[i + 1] <= 0xdfff) {
        cp = 0x10000 + ((cp - 0xd800) << 10) + (text[i + 1] - 0xdc00);
        i++;
      } else {
        cp = 0xfffd;
      }
    } else if (cp >= 0xdc00 && cp <= 0xdfff) {
      cp = 0xfffd;
    }
    if (cp < 0x80) {
      out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
      out.push_back(static_cast<char>(0xc0 | (cp >> 6)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    } else if (cp < 0x10000) {
      out.push_back(static_cast<char>(0xe0 | (cp >> 12)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    } else {
      out.push_back(static_cast<char>(0xf0 | (cp >> 18)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3f)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    }
  }
  return out;
}

std::u16string ToUtf16(const std::string& text) {
  std::u16string out;
  size_t i = 0;
  while (i < text.size()) {
    unsigned char c = static_cast<unsigned char>(text[i]);
    uint32_t cp;
    size_t length;
    if (c < 0x80) {
      cp = c;
      length = 1;
    } else if ((c & 0xe0) == 0xc0) {
      cp = c & 0x1f;
      length = 2;
    } else if ((c & 0xf0) == 0xe0) {
      cp = c & 0x0f;
      length = 3;
    } else if ((c & 0xf8) == 0xf0) {
      cp = c & 0x07;
      length = 4;
    } else {
      cp = 0xfffd;
      length = 1;
    }
    if (length > 1) {
      if (i + length > text.size()) {
        cp = 0xfffd;
        length = 1;
      } else {
        for (size_t j = 1; j < length; j++) {
          unsigned char next = static_cast<unsigned char>(text[i + j]);
          if ((next & 0xc0) != 0x80) {
            cp = 0xfffd;
            length = 1;
            break;
          }
          cp = (cp << 6) | (next & 0x3f);
        }
      }
    }
    i += length;
    if (cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) cp = 0xfffd;
    if (cp < 0x10000) {
      out.push_back(static_cast<char16_t>(cp));
    } else {
      cp -= 0x10000;
      out.push_back(static_cast<char16_t>(0xd800 + (cp >> 10)));
      out.push_back(static_cast<char16_t>(0xdc00 + (cp & 0x3ff)));
    }
  }
  return out;
}

struct Watch {
  std::mutex lock;
  std::condition_variable ready;
  std::vector<std::u16string> pending;
  bool overflow = false;
  bool wake = false;
  bool closed = false;
  std::atomic<bool> reading{false};
  FSEventStreamRef stream = nullptr;
  dispatch_queue_t queue = nullptr;
  std::string root;      // canonical (realpath) watched directory
  std::string raw_root;  // as passed, in case events echo it
};

std::mutex watches_lock;
std::map<uint64_t, std::shared_ptr<Watch>> watches;
uint64_t next_token = 0;

std::shared_ptr<Watch> Find(uint64_t token) {
  std::lock_guard<std::mutex> guard(watches_lock);
  auto it = watches.find(token);
  return it == watches.end() ? nullptr : it->second;
}

// The name of `path` relative to the watched root, or empty for the root
// itself and for paths outside it.
std::string RelativeName(const Watch& watch, const std::string& path) {
  for (const std::string& root : {watch.root, watch.raw_root}) {
    if (path == root) return {};
    if (path.size() > root.size() && path.compare(0, root.size(), root) == 0 &&
        path[root.size()] == '/') {
      return path.substr(root.size() + 1);
    }
  }
  return {};
}

void OnEvents(ConstFSEventStreamRef, void* info, size_t num_events, void* event_paths,
              const FSEventStreamEventFlags* event_flags, const FSEventStreamEventId*) {
  auto* held = static_cast<std::shared_ptr<Watch>*>(info);
  Watch& watch = **held;
  const char** paths = static_cast<const char**>(event_paths);
  std::lock_guard<std::mutex> guard(watch.lock);
  if (watch.closed) return;
  for (size_t i = 0; i < num_events; i++) {
    FSEventStreamEventFlags flags = event_flags[i];
    if ((flags & (kFSEventStreamEventFlagMustScanSubDirs | kFSEventStreamEventFlagUserDropped |
                  kFSEventStreamEventFlagKernelDropped | kFSEventStreamEventFlagRootChanged)) !=
        0) {
      watch.overflow = true;
      continue;
    }
    std::string relative = RelativeName(watch, paths[i]);
    if (relative.empty()) continue;
    std::u16string name = ToUtf16(relative);
    if (std::find(watch.pending.begin(), watch.pending.end(), name) == watch.pending.end()) {
      watch.pending.push_back(std::move(name));
    }
  }
  watch.ready.notify_all();
}

const void* RetainWatch(const void* info) {
  return new std::shared_ptr<Watch>(*static_cast<const std::shared_ptr<Watch>*>(info));
}

void ReleaseWatch(const void* info) {
  delete static_cast<const std::shared_ptr<Watch>*>(info);
}

}  // namespace

uint64_t OpenProfileWatch(const std::u16string& path, uint32_t* error) {
  *error = 0;
  std::string utf8 = ToUtf8(path);
  // The host realpath: the path is a host path, and FSEvents reports
  // canonical paths (a /tmp watch arrives as /private/tmp).
  using RealpathFn = char* (*)(const char*, char*);
  using ErrorFn = int* (*)();
  static RealpathFn realpath_fn =
      reinterpret_cast<RealpathFn>(dlsym(RTLD_NEXT, "realpath"));
  static ErrorFn error_fn = reinterpret_cast<ErrorFn>(dlsym(RTLD_NEXT, "__error"));
  char resolved[PATH_MAX];
  if (realpath_fn == nullptr || realpath_fn(utf8.c_str(), resolved) == nullptr) {
    *error = error_fn != nullptr ? static_cast<uint32_t>(*error_fn()) : EIO;
    return 0;
  }
  auto watch = std::make_shared<Watch>();
  watch->root = resolved;
  watch->raw_root = utf8;
  watch->queue = dispatch_queue_create("gesher.dexopt.watch", nullptr);
  if (watch->queue == nullptr) {
    *error = ENOMEM;
    return 0;
  }
  CFStringRef cf_path = CFStringCreateWithCString(kCFAllocatorDefault, resolved,
                                                  kCFStringEncodingUTF8);
  if (cf_path == nullptr) {
    dispatch_release(watch->queue);
    *error = ENOMEM;
    return 0;
  }
  const void* values[] = {cf_path};
  CFArrayRef paths = CFArrayCreate(kCFAllocatorDefault, values, 1, &kCFTypeArrayCallBacks);
  CFRelease(cf_path);
  if (paths == nullptr) {
    dispatch_release(watch->queue);
    *error = ENOMEM;
    return 0;
  }
  auto* held = new std::shared_ptr<Watch>(watch);
  FSEventStreamContext context{0, held, &RetainWatch, &ReleaseWatch, nullptr};
  watch->stream = FSEventStreamCreate(
      kCFAllocatorDefault, &OnEvents, &context, paths, kFSEventStreamEventIdSinceNow, 0,
      kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagWatchRoot);
  CFRelease(paths);
  if (watch->stream == nullptr) {
    delete held;
    dispatch_release(watch->queue);
    *error = EIO;
    return 0;
  }
  FSEventStreamSetDispatchQueue(watch->stream, watch->queue);
  // Armed before Java takes the installed-generation snapshot.
  if (!FSEventStreamStart(watch->stream)) {
    FSEventStreamInvalidate(watch->stream);
    FSEventStreamRelease(watch->stream);
    dispatch_release(watch->queue);
    *error = EIO;
    return 0;
  }
  std::lock_guard<std::mutex> guard(watches_lock);
  uint64_t token = ++next_token;
  watches.emplace(token, std::move(watch));
  return token;
}

bool ReadProfileWatch(uint64_t token, std::vector<std::u16string>* names, uint32_t* error) {
  names->clear();
  *error = 0;
  auto watch = Find(token);
  if (!watch) {
    *error = EBADF;
    return false;
  }
  if (watch->reading.exchange(true)) {
    *error = EBUSY;
    return false;
  }
  struct Reading {
    std::shared_ptr<Watch> watch;
    ~Reading() { watch->reading = false; }
  } reading{watch};
  std::unique_lock<std::mutex> guard(watch->lock);
  watch->ready.wait(guard, [&] {
    return watch->closed || watch->wake || watch->overflow || !watch->pending.empty();
  });
  if (watch->closed) {
    *error = ECANCELED;
    return false;
  }
  if (watch->wake) {
    watch->wake = false;
    return true;  // explicit package refresh; events stay pending
  }
  if (watch->overflow) {
    watch->overflow = false;
    watch->pending.clear();
    return true;  // empty names: Java rescans
  }
  *names = std::move(watch->pending);
  watch->pending.clear();
  return true;
}

void WakeProfileWatch(uint64_t token) {
  auto watch = Find(token);
  if (!watch) return;
  {
    std::lock_guard<std::mutex> guard(watch->lock);
    watch->wake = true;
  }
  watch->ready.notify_all();
}

void CloseProfileWatch(uint64_t token) {
  std::shared_ptr<Watch> watch;
  {
    std::lock_guard<std::mutex> guard(watches_lock);
    auto it = watches.find(token);
    if (it == watches.end()) return;
    watch = it->second;
    watches.erase(it);
  }
  {
    std::lock_guard<std::mutex> guard(watch->lock);
    watch->closed = true;
  }
  watch->ready.notify_all();
  // The stream's context holds the watch until Release; a reader blocked in
  // ReadProfileWatch holds its own reference and answers ECANCELED.
  FSEventStreamStop(watch->stream);
  FSEventStreamInvalidate(watch->stream);
  FSEventStreamRelease(watch->stream);
  dispatch_release(watch->queue);
}

}  // namespace gesher::dexopt
