// linux-vdso.so.1 for arm64 guest code (docs/arm64.md "vDSO").
//
// Linux maps a vDSO into every process and names it in the auxiliary vector
// (AT_SYSINFO_EHDR). arm64 code finds the kernel's time functions there, and
// some code checks for it or copies its functions (Appdome's loader in Clalit,
// #683, sizes a buffer from the vDSO's symbols). Gesher builds the same ELF
// image: the symbols arm64 Linux exports, at version LINUX_2.6.39, each one
// the system call the kernel's own vDSO falls back to.
#pragma once

#include <cstddef>
#include <cstdint>

namespace gesher::arm64 {

// The image's size: it fits in one 4 KiB page.
constexpr size_t kVdsoImageSize = 4096;

// Writes the image to `out` (kVdsoImageSize bytes). The image is
// position-independent (ET_DYN, linked at 0): the caller maps it anywhere.
// `text_offset` and `text_size` receive the code's range in the image.
void BuildVdsoImage(uint8_t* out, size_t* text_offset, size_t* text_size);

}  // namespace gesher::arm64
