#include "runner.h"

#include "machine.h"

#if SLOP_ENABLE_JIT
#include "jit.h"
#endif

#include <print>

bool runner_enable_jit(Machine* machine, JitMode jit) {
  if (jit == JitMode::Off) {
    return true;
  }
#if SLOP_ENABLE_JIT
  if (!jit_host_supported()) {
    if (jit == JitMode::On) {
      std::println(stderr, "JIT is not available on this host");
      return false;
    }
    return true;
  }
  machine->cache.jit = jit_create(machine->persistent);
  if (machine->cache.jit == nullptr) {
    if (jit == JitMode::On) {
      std::println(stderr, "could not create the JIT backend");
      return false;
    }
    return true;
  }
  return true;
#else
  (void)machine;
  if (jit == JitMode::On) {
    std::println(stderr, "this build has no JIT backend");
    return false;
  }
  return true;
#endif
}
