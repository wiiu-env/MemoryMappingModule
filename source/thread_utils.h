#pragma once

#include <coreinit/thread.h>

#include <cstdint>

// Runs entry(argc, argv) once on every core, one after another (core 2, 1, 0).
void RunThreadOnAllCores(OSThreadEntryPointFn entry, int argc, void *argv, uint32_t stack_size);
