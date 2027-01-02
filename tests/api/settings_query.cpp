// remixapi_QueryConfigVariableEXT before startup: which settings do something here.
#include "remix/remix_native_ext.h"
#include <cstdio>

int main() {
  struct Case {
    const char *key;
    remixapi_ErrorCode expected;
  };
  const Case cases[] = {{"rtx.native.backend", REMIXAPI_ERROR_CODE_SUCCESS},
                        {"rtx.native.vsync", REMIXAPI_ERROR_CODE_SUCCESS},
                        {"rtx.native.clearColor.r", REMIXAPI_ERROR_CODE_SUCCESS},
                        {"rtx.native.pathtrace.exposure", REMIXAPI_ERROR_CODE_SUCCESS},
                        {"rtx.native.pathtrace.sharcReset", REMIXAPI_ERROR_CODE_SUCCESS},
                        {"rtx.native.pathtrace.noSuchSetting", REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE},
                        {"rtx.native.sky.noSuchSetting", REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE},
                        {"rtx.enableRaytracing", REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE},
                        {"other.setting", REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE},
                        {"", REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS},
                        {nullptr, REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS}};
  int failures = 0;
  for (const auto &test : cases)
    if (const auto result = remixapi_QueryConfigVariableEXT(test.key); result != test.expected) {
      std::fprintf(stderr, "%s: %d instead of %d\n", test.key ? test.key : "(null)", int(result), int(test.expected));
      ++failures;
    }
  return failures ? 1 : 0;
}
