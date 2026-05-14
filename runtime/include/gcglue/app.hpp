#pragma once

#include <string>

#include "gcglue/runtime.hpp"

namespace gcglue {

class GCApp {
 public:
  GCApp(std::string name, const ImageDefinition& image, RuntimeConfig config = {});
  virtual ~GCApp() = default;

  int Run(int argc, char** argv);

 protected:
  virtual void OnPreSetup(RuntimeConfig& config);
  virtual void OnPostSetup(Runtime& runtime);
  virtual void OnPreLaunch(Runtime& runtime);
  virtual void OnPostLaunch(Runtime& runtime, const RuntimeProbeResult& result);

 private:
  std::string name_;
  const ImageDefinition& image_;
  RuntimeConfig config_;
};

} // namespace gcglue
