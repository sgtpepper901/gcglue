#pragma once

#include <gcglue/runtime.hpp>

namespace sample_app {

inline gcglue::RuntimeConfig DefaultRuntimeConfig() {
  gcglue::RuntimeConfig config;
  config.mem1_size = 25165824u;
  config.aram_size = 16777216u;
  config.headless = true;
  return config;
}

inline void RegisterImports(gcglue::Runtime& runtime) {
  runtime.RegisterDefaultDevices();
}

} // namespace sample_app
