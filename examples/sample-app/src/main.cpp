#include <gcglue/app.hpp>

#include "generated/gc_image.hpp"
#include "generated/imports.hpp"

namespace {

class Sample_appApp final : public gcglue::GCApp {
 public:
  Sample_appApp()
      : gcglue::GCApp("Sample App", sample_app::GetImageDefinition(),
                      sample_app::DefaultRuntimeConfig()) {}

 protected:
  void OnPreLaunch(gcglue::Runtime& runtime) override {
    sample_app::RegisterImports(runtime);
  }
};

} // namespace

int main(int argc, char** argv) {
  Sample_appApp app;
  return app.Run(argc, argv);
}
