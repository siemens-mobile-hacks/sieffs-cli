// The binding is registered before Node starts, so it is reachable through
// process._linkedBinding with no addon file on disk.
#include <node.h>
#include <node_api.h>
#include <vector>

extern "C" napi_value napi_register_module_v1(napi_env, napi_value);
static napi_module driver = {NAPI_MODULE_VERSION,
                             0,
                             __FILE__,
                             napi_register_module_v1,
                             "sieffs",
                             nullptr,
                             {}};
static char code[] =
#include "bundle.inc"
    ;

int main(int argc, char **argv) {
  napi_module_register(&driver);
  static char eval[] = "-e", end[] = "--", app[] = "sieffs";
  std::vector<char *> args{argv[0], eval, code, end, app};
  args.insert(args.end(), argv + 1, argv + argc);
  args.push_back(nullptr);
  return node::Start(static_cast<int>(args.size() - 1), args.data());
}
