/* Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0 */

#include <pthread.h>

void gesher_n06_atfork_record(int which);

static int instance;  // .bss: 1 in each fresh copy

static void prepare(void) { gesher_n06_atfork_record(0); }
static void parent(void) { gesher_n06_atfork_record(1); }
static void child(void) { gesher_n06_atfork_record(2); }

int gesher_n06_atfork_instance(void) { return instance; }

__attribute__((constructor)) static void initialize(void) {
  ++instance;
  gesher_n06_atfork_record(3);
  pthread_atfork(prepare, parent, child);
}
__attribute__((destructor)) static void finalize(void) { gesher_n06_atfork_record(4); }
