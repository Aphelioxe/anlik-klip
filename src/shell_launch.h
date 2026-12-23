#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <string>

// Opens a file, folder, URL or program on the user's behalf. When this process is
// elevated the launch is handed to the desktop shell, so the child is NOT elevated
// and user-writable HKCU handlers cannot obtain the administrator token.
bool LaunchForUser(const std::wstring& file, const std::wstring& params = std::wstring());

// Full path of explorer.exe: never resolve it by bare name.
std::wstring ExplorerExePath();
