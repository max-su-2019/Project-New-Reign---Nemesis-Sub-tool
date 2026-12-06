# HKX Extractor

HKX Extractor is a Windows DLL that compares an original file with an edited copy and writes Nemesis patch text. It supports Havok Behavior and Character files, AnimData, and AnimSetData.

## Build

Use Visual Studio 2022 with MSVC `v143`, the Windows SDK, and Boost 1.72 headers and libraries for the target architecture. The project detects an extracted Boost 1.72 tree under `.deps/boost_1_72_0/`, with `.deps/boost/` as the fallback location. It detects libraries in `lib64-msvc-14.2`, `lib32-msvc-14.2`, `stage/lib`, or `lib`. These defaults also apply when opening either solution in Visual Studio. Set the MSBuild properties `BoostRoot` and `BoostLibraryDir` to use a different installation.

Run this from the repository root in a Visual Studio Developer PowerShell.

```powershell
MSBuild.exe .\T2\T2.sln /m /p:Configuration=Release /p:Platform=x64
```

Release x64 builds always produce `T2/x64/Release/HKX_Extractor.dll` and `T2/x64/Release/HKX_Extractor.lib`, whether building either solution or the project directly. The DLL and its host must have the same architecture. The Release x64 DLL uses the Microsoft Visual C++ runtime.

## Call from C++

Include `HKX_Extractor.h`, link against `HKX_Extractor.lib`, and make the DLL available to your application. Dynamic loaders can resolve the C export `GenerateBehaviorPatchFiles` by name with `GetProcAddress`. [Public header](T2/HKX_Extractor.h)

```cpp
#include "HKX_Extractor.h"

bool ok = GenerateBehaviorPatchFiles(
    "mymod",
    R"(D:\inputs\original.xml)",
    R"(D:\inputs\edited.xml)",
    R"(D:\patches\mymod\staggerbehavior)");
```

Use 4 to 6 ASCII letters or digits for the mod code. The DLL lowercases it before writing the patch. All three paths are UTF-8. Pass the desired output directory as the fourth argument. Relative paths are resolved against the host's working directory.

Behavior and Character patches are written directly into the requested directory. AnimData and AnimSetData keep their project subdirectories inside it. The DLL creates missing directories and replaces files whose names match generated patches. Other files in the directory are preserved. Calls in the same process can run consecutively or from multiple threads.

The function returns `true` when patch generation succeeds and `false` on failure. Identical compared inputs return `false` with an error and do not write or replace patch files. Pair inputs of the same type and use the same first-person or third-person variant for Behavior. Binary HKX input must be a 32-bit packfile. The DLL runs `hkxcmd.exe` on each `.hkx` input before comparing it, including files that already contain Havok XML. Place the converter beside the DLL or in the host's working directory. Use the `.xml` extension for Havok XML you want the DLL to read directly.

## Generate a Pandora XML patch

```cpp
bool ok = GeneratePandoraPatchFile(
    "mymod", "defaultmale",
    R"(D:\inputs\staggerbehavior.hkx)",
    R"(D:\inputs\edited\staggerbehavior.hkx)",
    R"(D:\patches)");
```

Pass the Pandora project identifier as `projectName` and the output directory as `outputPath`. `projectName` must be non-empty and contain only ASCII letters and digits (`A-Z`, `a-z`, `0-9`); its case is preserved. The program creates the directory if needed and generates the filename. This example writes `defaultmale~staggerbehavior.xml`. Character input produces `<projectName>_character.xml`. Pandora uses the filename to identify the target.

The API accepts Behavior and Character pairs. The DLL runs `hkxcmd.exe` on each `.hkx` input before comparing it, including files that already contain Havok XML. Binary HKX input must be a 32-bit packfile. Put `hkxcmd.exe` beside the DLL or in the host's working directory. Use the `.xml` extension for Havok XML you want the DLL to read directly.

Each successful call writes one XML file. Identical compared inputs return `false` with an error and do not write or replace patch files. Existing nodes use path edits derived from the Nemesis change blocks. Array entries use `append` and `remove`. The API reports an error if append would change the intended order or if Pandora's deserializer requires a separate array length update.

Consecutive changed values within the same Nemesis block and XML text path share one `replace` operation with `skip`, `old`, and `new`. Unchanged values, block boundaries, and array additions or removals end the merged range.

## Character animation patches

To add animation entries, edit the `animationNames` list in `hkbCharacterStringData` and set its `numelements` to the total number of entries. Pass the original and edited Character files to `GenerateBehaviorPatchFiles`. An animation-list edit produces a text patch named after the node ID, such as `#0029.txt`.

An empty `hkbVariableValueSet.wordVariableValues` list is valid. When word values change, the patch records the count and values for each version. If the declared word count and the values read from the file disagree, the DLL reports a generation error.

## Read an error

After `GenerateBehaviorPatchFiles` or `GeneratePandoraPatchFile` returns `false`, call `GetBehaviorPatchLastError()` on the same thread. It returns a NUL-terminated message of up to 4095 bytes. The DLL owns the string, which is valid until the next generation call on that thread or thread exit. The function returns an empty string before the first call and after a successful call.

```cpp
if (!ok) {
    const char* message = GetBehaviorPatchLastError();
    // Display the message or copy it into your application's log.
}
```

For Python `ctypes`, set the getter's `argtypes` to `()` and its `restype` to `ctypes.c_char_p`. The getter returns the message as Python bytes.

[Implementation review](IMPLEMENTATION_REVIEW.md)
