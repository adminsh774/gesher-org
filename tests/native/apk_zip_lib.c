// A library apk_zip_dlopen_test stores in test APKs (STORED, 4096-aligned,
// as zipalign -p leaves lib/<abi>/*.so) and opens by "<apk>!/<entry>" paths,
// as bionic's linker opens them. Its exports report what the loaded copy sees
// from inside: its constructor, its own path through dladdr and
// dl_iterate_phdr, and the bionic shim's dlopen (with flags), android_dlopen_ext
// and dlerror for guest callers.
#define _GNU_SOURCE
#include <android/dlext.h>
#include <dlfcn.h>
#include <link.h>
#include <stddef.h>
#include <stdint.h>

static int g_init_value;

__attribute__((constructor)) static void apk_zip_init(void) { g_init_value = 695; }

int apk_zip_init_value(void) { return g_init_value; }

void* apk_zip_dlopen(const char* path) { return dlopen(path, RTLD_NOW); }

const char* apk_zip_dlerror(void) { return dlerror(); }

void* apk_zip_dlopen_flags(const char* path, int flags) { return dlopen(path, flags); }

void* apk_zip_dlopen_ext(const char* path, int flags, uint64_t ext_flags) {
  android_dlextinfo info = {0};
  info.flags = ext_flags;
  return android_dlopen_ext(path, flags, &info);
}

const char* apk_zip_dladdr_name(void) {
  Dl_info info;
  if (dladdr((const void*)&apk_zip_init_value, &info) == 0) return NULL;
  return info.dli_fname;
}

struct phdr_query {
  uintptr_t address;
  const char* name;
};

static int find_self(struct dl_phdr_info* info, size_t size, void* data) {
  (void)size;
  struct phdr_query* query = (struct phdr_query*)data;
  for (int i = 0; i < info->dlpi_phnum; ++i) {
    const ElfW(Phdr)* ph = &info->dlpi_phdr[i];
    if (ph->p_type != PT_LOAD) continue;
    uintptr_t start = info->dlpi_addr + ph->p_vaddr;
    if (query->address >= start && query->address < start + ph->p_memsz) {
      query->name = info->dlpi_name;
      return 1;
    }
  }
  return 0;
}

const char* apk_zip_phdr_name(void) {
  struct phdr_query query = {(uintptr_t)&apk_zip_init_value, NULL};
  dl_iterate_phdr(find_self, &query);
  return query.name;
}
