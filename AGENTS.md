# Program language

- Write all program-authored string literals in English, including CLI and UI text, help, diagnostics, errors, logs, generated reports, and test expectations.
- Use English or culture-invariant formatting for program-generated output so it is consistent across system locales.
- Preserve user-provided data, paths, external identifiers, and protocol values verbatim when required by the program.

# Build output

- Always place the latest Release x64 build artifacts in `T2/x64/Release/` relative to the repository root.
- Use that directory for every Release x64 build. If a verification build uses a temporary output directory, copy the final DLL and matching build artifacts to `T2/x64/Release/` before reporting completion.
