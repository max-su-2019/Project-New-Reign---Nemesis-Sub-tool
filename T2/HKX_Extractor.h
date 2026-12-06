#pragma once

#ifdef __cplusplus
extern "C" {
#else
#include <stdbool.h>
#endif

#ifdef HKX_EXTRACTOR_BUILD
#define HKX_EXTRACTOR_API
#else
#define HKX_EXTRACTOR_API __declspec(dllimport)
#endif

// Paths are UTF-8. outputPath is the directory that receives the patch files.
// Identical compared inputs return false and set the last error without writing patches.
HKX_EXTRACTOR_API bool __cdecl GenerateBehaviorPatchFiles(
	const char* modCode, const char* originalFile, const char* editedFile, const char* outputPath);

// Writes one Pandora XML patch. outputPath is the directory that receives the patch file.
// The filename uses projectName and the original behavior filename, or projectName_character.
// Paths are UTF-8. projectName must be non-empty and contain only ASCII letters or digits.
// Identical compared inputs return false and set the last error without writing patches.
// Each .hkx input runs through hkxcmd.exe, including Havok XML. Binary HKX must be 32-bit.
HKX_EXTRACTOR_API bool __cdecl GeneratePandoraPatchFile(
	const char* modCode, const char* projectName, const char* originalFile,
	const char* editedFile, const char* outputPath);

// Returns the calling thread's last failure message, or an empty string.
// DLL-owned storage is valid until the next generation call on this thread or thread exit.
HKX_EXTRACTOR_API const char* __cdecl GetBehaviorPatchLastError(void);

#undef HKX_EXTRACTOR_API

#ifdef __cplusplus
}
#endif
