// Darwin entry for dalvikvm: initialize Gesher's process defaults, then
// run upstream ART's main (renamed gesher_dalvikvm_main at compile time,
// as on Windows). argv is already UTF-8; TMPDIR comes from the host
// environment (macOS provides a per-user temporary directory).
#include <cstdio>
#include <cstdlib>

#include <gesher/storage_policy.h>
#include <gesher/system_properties.h>

int gesher_dalvikvm_main(int argc, char** argv);
extern "C" void gesher_start_job_death_watch(void);

int main(int argc, char** argv) {
  gesher_start_job_death_watch();
  gesher::InitializeExternalStoragePolicy();
  if (!gesher::properties::Initialize()) {
    std::fprintf(stderr, "dalvikvm: cannot initialize system properties\n");
    return EXIT_FAILURE;
  }
  return gesher_dalvikvm_main(argc, argv);
}
