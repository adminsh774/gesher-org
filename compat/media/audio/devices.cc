// Gesher media: device routing logic (devices.h). Portable; no host calls.

#include "devices.h"

#include <algorithm>

namespace gesher::media {

DeviceRouter::DeviceRouter(DeviceBackend* backend, std::function<uint64_t()> now_ms, uint64_t settle_ms)
    : backend_(backend), now_ms_(std::move(now_ms)), settle_ms_(settle_ms) {
  // The backend's callback only marks the sides stale; Refresh re-asks the
  // backend when a side is stale or has a change waiting out its settle time,
  // so the engine's 10 ms polling does not walk the device list every tick.
  backend_->SetChangeCallback([this] {
    dirty_[0].store(true);
    dirty_[1].store(true);
  });
}

DeviceRouter::~DeviceRouter() { backend_->SetChangeCallback(nullptr); }

std::vector<DeviceInfo> DeviceRouter::Devices(Direction dir) {
  std::vector<DeviceInfo> devices = backend_->List(dir);
  const uint64_t def = backend_->DefaultDevice(dir);
  for (DeviceInfo& d : devices) {
    d.direction = dir;
    d.is_default = d.id != 0 && d.id == def;
  }
  // Ids are never 0 and never repeat: drop a backend's malformed entries
  // rather than route to them.
  devices.erase(std::remove_if(devices.begin(), devices.end(), [](const DeviceInfo& d) { return d.id == 0; }),
                devices.end());
  std::sort(devices.begin(), devices.end(), [](const DeviceInfo& a, const DeviceInfo& b) { return a.id < b.id; });
  devices.erase(std::unique(devices.begin(), devices.end(),
                            [](const DeviceInfo& a, const DeviceInfo& b) { return a.id == b.id; }),
                devices.end());
  return devices;
}

bool DeviceRouter::Select(Direction dir, uint64_t id) {
  if (id != 0) {
    bool present = false;
    for (const DeviceInfo& d : Devices(dir)) present = present || d.id == id;
    if (!present) return false;
  }
  {
    std::lock_guard<std::mutex> lock(mu_);
    side_[static_cast<int>(dir)].selected = id;
  }
  dirty_[static_cast<int>(dir)].store(true);
  return true;
}

uint64_t DeviceRouter::Selected(Direction dir) const {
  std::lock_guard<std::mutex> lock(mu_);
  return side_[static_cast<int>(dir)].selected;
}

uint64_t DeviceRouter::Candidate(Direction dir, const std::vector<DeviceInfo>& devices, uint64_t def) const {
  const uint64_t selected = side_[static_cast<int>(dir)].selected;
  if (selected != 0) {
    for (const DeviceInfo& d : devices) {
      if (d.id == selected) return selected;
    }
  }
  for (const DeviceInfo& d : devices) {
    if (d.id == def) return def;
  }
  return 0;  // a default the list does not show is not a device to open
}

void DeviceRouter::Refresh(Direction dir) {
  const int side = static_cast<int>(dir);
  // One refresher at a time, from the staleness check to the apply: the
  // snapshot is taken and applied inside this lock, so two refreshers that
  // straddle an unplug cannot apply the staler snapshot last. (dirty_ is
  // cleared before the snapshot, so a change that arrives while it is being
  // taken re-marks the side stale and is picked up by the next Refresh.) The
  // backend may take its own lock but never calls back into the router while
  // it holds it, so holding refresh_mu_ across the backend calls cannot
  // deadlock.
  std::lock_guard<std::mutex> refresh_lock(refresh_mu_);
  {
    std::lock_guard<std::mutex> lock(mu_);
    const Side& s = side_[side];
    if (s.resolved && !s.has_pending && !dirty_[side].load()) return;
  }
  dirty_[side].store(false);
  // The backend is asked outside the lock: it may take its own.
  const std::vector<DeviceInfo> devices = Devices(dir);
  const uint64_t def = backend_->DefaultDevice(dir);
  const uint64_t now = now_ms_();
  std::lock_guard<std::mutex> lock(mu_);
  Side& s = side_[static_cast<int>(dir)];
  const uint64_t candidate = Candidate(dir, devices, def);
  if (!s.resolved) {
    s.resolved = true;
    s.effective = candidate;
    s.generation++;
    s.has_pending = false;
    return;
  }
  if (candidate == s.effective) {
    s.has_pending = false;  // it came back (or never left): nothing to apply
    return;
  }
  bool effective_alive = false;
  for (const DeviceInfo& d : devices) effective_alive = effective_alive || d.id == s.effective;
  if (!effective_alive) {
    // The device the stream is on is gone: apply now.
    s.effective = candidate;
    s.generation++;
    s.has_pending = false;
    return;
  }
  if (!s.has_pending || s.pending != candidate) {
    s.has_pending = true;
    s.pending = candidate;
    s.pending_since = now;
    if (settle_ms_ != 0) return;
  }
  if (now - s.pending_since >= settle_ms_) {
    s.effective = candidate;
    s.generation++;
    s.has_pending = false;
  }
}

uint64_t DeviceRouter::Route(Direction dir) {
  Refresh(dir);
  std::lock_guard<std::mutex> lock(mu_);
  return side_[static_cast<int>(dir)].effective;
}

uint64_t DeviceRouter::RouteGeneration(Direction dir) {
  Refresh(dir);
  std::lock_guard<std::mutex> lock(mu_);
  return side_[static_cast<int>(dir)].generation;
}

bool DeviceRouter::ShouldReopen(Direction dir, uint64_t current, uint64_t* target) {
  const uint64_t route = Route(dir);
  if (target != nullptr) *target = route;
  return route != current;
}

}  // namespace gesher::media
