// Standalone replay client. Always run our bundled entry point with isolated Python paths.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <string>
#include <vector>

extern "C" __declspec(dllexport) void renderdoc__replay__marker()
{
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
  wchar_t exe[32768] = {};
  DWORD len = GetModuleFileNameW(NULL, exe, 32768);
  if(!len || len >= 32768)
    return 120;
  std::wstring dir(exe, len);
  dir.resize(dir.find_last_of(L"\\/"));
  if(!SetDllDirectoryW(dir.c_str()))
    return 121;
  HMODULE dll = LoadLibraryExW((dir + L"\\python36.dll").c_str(), NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
  if(!dll)
    return 122;
  typedef void(__cdecl *Setter)(const wchar_t *);
  typedef int(__cdecl *Entry)(int, wchar_t **);
  Setter home = (Setter)GetProcAddress(dll, "Py_SetPythonHome");
  Setter path = (Setter)GetProcAddress(dll, "Py_SetPath");
  Setter program = (Setter)GetProcAddress(dll, "Py_SetProgramName");
  Entry entry = (Entry)GetProcAddress(dll, "Py_Main");
  if(!home || !path || !program || !entry)
    return 123;
  std::wstring scripts = dir + L"\\frame_analysis";
  std::wstring file = scripts + L"\\frames.py";
  std::wstring search = dir + L"\\python36.zip;" + dir + L";" + dir + L"\\pymodules;" + scripts;
  home(dir.c_str());
  path(search.c_str());
  program(exe);
  SetEnvironmentVariableW(L"QT_QPA_PLATFORM_PLUGIN_PATH", (dir + L"\\qtplugins\\platforms").c_str());
  int argc = 0;
  wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  if(!argv)
    return 124;
  wchar_t isolated[] = L"-I", noCache[] = L"-B";
  std::vector<wchar_t *> args = {exe, isolated, noCache, &file[0]};
  for(int i = 1; i < argc; i++)
    args.push_back(argv[i]);
  args.push_back(NULL);
  int status = entry(int(args.size() - 1), args.data());
  LocalFree(argv);
  return status;
}
