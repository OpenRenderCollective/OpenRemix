// Independent versioned USD ABI. No additions to the Remix 0.1003 interface.
#pragma once
#include "remix_c.h"
typedef uint64_t remixapi_USDSceneHandleEXT;
typedef struct remixapi_USDLoadOptionsEXT {
  uint32_t structSize, version; // sizeof, 1
  const char *path;             // UTF-8 capture/project path
  double hostMetersPerUnit;     // 0: retain capture metadata
  uint32_t hostUpAxis;          // 0: retain metadata, 1: Y, 2: Z
  uint32_t reserved;
} remixapi_USDLoadOptionsEXT;
typedef struct remixapi_USDDrawOptionsEXT {
  uint32_t structSize, version; // sizeof, 1
  remixapi_Bool useStageCamera;
  float aspectRatio;
} remixapi_USDDrawOptionsEXT;
typedef struct remixapi_USDDiagnosticsEXT {
  uint32_t structSize, version;
  uint64_t meshes, materials, lights, cameras, generation;
  double metersPerUnit;
  uint32_t upAxis, warnings;
  char message[1024];
} remixapi_USDDiagnosticsEXT;
typedef struct remixapi_USDModsOptionsEXT {
  uint32_t structSize, version;
  const char *directory;
  double hostMetersPerUnit;
  uint32_t hostUpAxis;
  remixapi_Bool watch;
} remixapi_USDModsOptionsEXT;

// Optional host files for textures missing on disk. Paths are absolute, normalized UTF-8.
// A null destination asks for the file size (zero if absent). Otherwise return exactly
// bytes read or zero on failure. The host must support simultaneous range reads from
// loader threads, must not re-enter Remix, and must keep userData valid until reset
// (pass NULL) or Shutdown. Install before Startup. The descriptor is copied.
typedef uint64_t(REMIXAPI_PTR *PFN_remixapi_ReadTextureEXT)(void *userData, const char *path, uint64_t offset,
                                                            void *destination, uint64_t bytes);
typedef struct remixapi_TextureReaderEXT {
  uint32_t structSize, version; // sizeof, 1
  void *userData;
  PFN_remixapi_ReadTextureEXT read;
  uint64_t cacheKey; // Nonzero. Change when the set of available paths changes.
} remixapi_TextureReaderEXT;
#ifdef __cplusplus
extern "C" {
#endif
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_SetTextureReaderEXT(const remixapi_TextureReaderEXT *);
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_ConfigureUSDModsEXT(const remixapi_USDModsOptionsEXT *);
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_GetUSDModsDiagnosticEXT(char *, uint32_t);
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_LoadUSDSceneEXT(const remixapi_USDLoadOptionsEXT *,
                                                                   remixapi_USDSceneHandleEXT *);
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_DrawUSDSceneEXT(remixapi_USDSceneHandleEXT,
                                                                   const remixapi_USDDrawOptionsEXT *);
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_ReloadUSDSceneEXT(remixapi_USDSceneHandleEXT);
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_DestroyUSDSceneEXT(remixapi_USDSceneHandleEXT);
// Handle 0 returns the last load failure on the calling thread.
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_GetUSDDiagnosticsEXT(remixapi_USDSceneHandleEXT,
                                                                        remixapi_USDDiagnosticsEXT *);
// How many mods load now, or will because their files changed; as Remix Plus's
// function of this name. The mods load while frames go on, so a host can keep its
// loading screen up until this is 0. A change to a mod's own mod.usd* is seen within
// about 0.1 s of frames, one to any other of its files within seconds: the count is 0
// until then. A mod that cannot be read counts as finished (GetUSDModsDiagnosticEXT
// says why), and so does a load that stands still for two minutes. Any thread; it
// never waits. 0 in a runtime without USD.
typedef uint32_t(REMIXAPI_PTR *PFN_remixapi_GetLoadingModCount)(void);
REMIXAPI uint32_t REMIXAPI_CALL remixapi_GetLoadingModCount(void);
#ifdef __cplusplus
}
#endif
