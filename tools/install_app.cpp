#include "InstallCore.h"

namespace
{
std::wstring ResolveSourceDir(const std::wstring& exeDir)
{
    if (cr3setup::FileExists(exeDir + L"\\" + cr3setup::kMainDllName))
        return exeDir;
    if (cr3setup::FileExists(exeDir + L"\\bin\\" + cr3setup::kMainDllName))
        return exeDir + L"\\bin";
    return {};
}
} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int)
{
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    const std::wstring exeDir = cr3setup::GetExecutableDir();
    const std::wstring srcDir = ResolveSourceDir(exeDir);

    const int exitCode = cr3setup::RunCodecSetupApp(
        hInstance,
        [&](std::wstring& outErr) {
            if (srcDir.empty() || !cr3setup::FileExists(srcDir + L"\\libraw.dll"))
            {
                outErr = cr3setup::L(
                    L"CR3WICCodec.dll or libraw.dll was not found in the package folder.\n"
                    L"Please extract the complete release ZIP before running Install.exe.",
                    L"CR3WICCodec.dll oder libraw.dll wurde im Paketordner nicht gefunden.\n"
                    L"Bitte entpacken Sie zuerst das vollständige Release-ZIP vor dem Start von Install.exe.");
                return false;
            }
            return true;
        },
        [&](const std::wstring& targetDir,
            const cr3setup::ProgressReporter* progress,
            uint64_t& outWrittenBytes,
            std::wstring& outErr) {
            outWrittenBytes = 0;
            if (progress)
                progress->Report(42, cr3setup::L(L"Cleaning target folder...", L"Zielordner wird bereinigt..."));

            if (_wcsicmp(srcDir.c_str(), targetDir.c_str()) != 0)
                cr3setup::CleanInstallDirectoryLockSafe(targetDir);
            else
                cr3setup::CleanupLegacyFilesInPlace(targetDir);

            const wchar_t* requiredFiles[] = {cr3setup::kMainDllName, L"libraw.dll"};
            for (const wchar_t* name : requiredFiles)
            {
                if (progress)
                {
                    progress->Report(
                        52,
                        std::wstring(cr3setup::L(L"Copying ", L"Kopiere ")) + name + L"...");
                }
                const std::wstring src = srcDir + L"\\" + name;
                const std::wstring dst = targetDir + L"\\" + name;
                DWORD copyErr = ERROR_SUCCESS;
                if (!cr3setup::CopyFileLockSafe(src, dst, copyErr))
                {
                    std::wstring hint;
                    if (copyErr == ERROR_SHARING_VIOLATION || copyErr == ERROR_ACCESS_DENIED)
                    {
                        hint = cr3setup::L(
                            L"\n\nHint: The file may currently be locked by Windows Explorer. "
                            L"Please close Explorer windows (or sign out briefly) and try again.",
                            L"\n\nHinweis: Die Datei ist eventuell noch vom Windows Explorer gesperrt. "
                            L"Bitte Explorer-Fenster schließen (oder kurz abmelden) und erneut versuchen.");
                    }
                    outErr =
                        std::wstring(cr3setup::L(L"Failed to copy ", L"Fehler beim Kopieren von ")) +
                        name +
                        cr3setup::L(L" to:\n", L" nach:\n") +
                        dst + L"\n\n" + cr3setup::FormatWin32Error(copyErr) + hint;
                    return false;
                }
                WIN32_FILE_ATTRIBUTE_DATA fad{};
                if (GetFileAttributesExW(dst.c_str(), GetFileExInfoStandard, &fad))
                    outWrittenBytes += (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
            }

            if (progress)
                progress->Report(68, cr3setup::L(L"Copying tools & notices...", L"Werkzeuge & Hinweise werden kopiert..."));

            const wchar_t* optionalFiles[] = {
                L"vcomp140.dll",
                L"test_decoder.exe",
                L"Uninstall.exe",
                L"README.md",
                L"LICENSE",
                L"THIRD_PARTY_NOTICES.md",
                L"LICENSE.LGPL.LibRaw.txt",
                L"LICENSE.CDDL.LibRaw.txt",
                L"COPYRIGHT.LibRaw.txt"};
            for (const wchar_t* name : optionalFiles)
            {
                const std::wstring src = cr3setup::FileExists(srcDir + L"\\" + name)
                    ? (srcDir + L"\\" + name)
                    : (exeDir + L"\\" + name);
                if (cr3setup::FileExists(src))
                {
                    const std::wstring dst = targetDir + L"\\" + name;
                    DWORD ignoredErr = 0;
                    if (cr3setup::CopyFileLockSafe(src, dst, ignoredErr))
                    {
                        WIN32_FILE_ATTRIBUTE_DATA fad{};
                        if (GetFileAttributesExW(dst.c_str(), GetFileExInfoStandard, &fad))
                            outWrittenBytes += (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
                    }
                }
            }

            if (progress)
                progress->Report(78, cr3setup::L(L"Copying helper scripts...", L"Hilfsskripte werden kopiert..."));

            const std::wstring targetScriptsDir = targetDir + L"\\scripts";
            cr3setup::EnsureDirRecursive(targetScriptsDir);
            const wchar_t* scriptFiles[] = {L"install.ps1", L"uninstall.ps1", L"update.ps1"};
            for (const wchar_t* scriptName : scriptFiles)
            {
                const std::wstring rel = std::wstring(L"\\scripts\\") + scriptName;
                const std::wstring src = cr3setup::FileExists(srcDir + rel) ? (srcDir + rel) : (exeDir + rel);
                if (cr3setup::FileExists(src))
                {
                    DWORD ignoredErr = 0;
                    cr3setup::CopyFileLockSafe(src, targetScriptsDir + L"\\" + scriptName, ignoredErr);
                }
            }
            return true;
        });

    CoUninitialize();
    return exitCode;
}
