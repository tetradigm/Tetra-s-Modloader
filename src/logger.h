#pragma once

#include "common.h"

namespace tml::logger {

enum class Level : int {
    ErrorWarn = 0,
    Info = 1,
    Debug = 2,
};

void Init(HMODULE selfModule);
void Shutdown();

void SetLevel(int level);
int GetLevel();

const std::wstring& GetDllDir();
const std::wstring& GetDllPath();
const std::wstring& GetDllName();
const std::wstring& GetExeDir();
const std::wstring& GetExeName();
const std::wstring& GetLogPath();

void OpenConsole();
void CloseConsole();
bool IsConsoleOpen();
void ToggleConsole();

void InstallCrashHandler();
void UninstallCrashHandler();

void Log(Level lvl, const char* fmt, ...);
void LogError(const char* fmt, ...);
void LogWarn(const char* fmt, ...);
void LogInfo(const char* fmt, ...);
void LogDebug(const char* fmt, ...);

void LogRawLine(const std::string& line);
std::vector<std::string> GetRecentLines();
void ClearRecentLines();

} // namespace tml::logger
