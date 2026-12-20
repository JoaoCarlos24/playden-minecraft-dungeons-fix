/*
 * cef-single-process-shim: a libcef.dll that sits in front of the real one
 * (renamed libcef_real.dll) and makes Chromium run in a single process.
 *
 * Why: Unreal Engine 4 games show their Microsoft/Xbox sign-in in an embedded
 * Chromium (CEF). CEF normally starts helper programs (UnrealCEFSubProcess.exe)
 * for rendering, GPU and so on. A PS5 title cannot start other processes, so
 * the sign-in page never loads. In single-process mode those helpers run as
 * threads inside the game instead.
 *
 * Every export except cef_initialize is forwarded to libcef_real.dll by the
 * .def file. cef_initialize wraps the game's cef_app_t so that, when CEF asks
 * the app to edit the browser command line, our switches are added before
 * the game's handler runs (that handler releases the command line object).
 *
 * The switches come from cef_shim_switches.txt next to this DLL (one per line,
 * "name" or "name=value", '#' starts a comment), or from built-in defaults when
 * the file is missing. Everything is logged to cef_shim.log next to this DLL.
 */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <stdarg.h>
#include <string.h>
#include <wchar.h>

/* No C runtime: these come from ntdll.dll, which every process has. */
int __cdecl _vsnprintf(char* buf, size_t count, const char* fmt, va_list ap);
int __cdecl _snprintf(char* buf, size_t count, const char* fmt, ...);

static void append_file(const wchar_t* path, const char* data, int len) {
  HANDLE h = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                         NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
  if (h == INVALID_HANDLE_VALUE) return;
  DWORD written;
  WriteFile(h, data, (DWORD)len, &written, NULL);
  CloseHandle(h);
}

/* ---- Minimal CEF C API types (layout stable from CEF 3.2987 to 4.4472) ---- */

typedef unsigned short char16;
typedef struct {
  char16* str;
  size_t length;
  void (*dtor)(char16* str);
} cef_string_t;
typedef cef_string_t* cef_string_userfree_t;

typedef void* cef_fn;

/* Base callbacks (3 before CEF 3538, 4 after) come first in every object.
 * cef_app_t = base, then: on_before_command_line_processing,
 * on_register_custom_schemes, get_resource_bundle_handler,
 * get_browser_process_handler, get_render_process_handler. */
#define APP_METHODS 5
/* Indexes of cef_command_line_t methods after the base callbacks. */
enum { CL_GET_COMMAND_LINE_STRING = 7, CL_APPEND_SWITCH = 14, CL_APPEND_SWITCH_WITH_VALUE = 15 };

typedef void (*on_before_cl_fn)(void* self, const cef_string_t* process_type,
                                 void* command_line);
typedef cef_string_userfree_t (*cl_get_string_fn)(void* self);
typedef void (*cl_append_switch_fn)(void* self, const cef_string_t* name);
typedef void (*cl_append_switch_value_fn)(void* self, const cef_string_t* name,
                                          const cef_string_t* value);
typedef int (*cef_initialize_fn)(const void* args, const void* settings,
                                 void* app, void* sandbox_info);
typedef void (*cef_userfree_free_fn)(cef_string_userfree_t str);
typedef int (*cef_version_info_fn)(int entry);

/* ---- Globals ---- */

static HMODULE g_real, g_self;
static wchar_t g_dir[MAX_PATH];
static size_t g_base_callbacks = 4;
static on_before_cl_fn g_orig_on_before_cl;
static cef_userfree_free_fn g_userfree_free;
static CRITICAL_SECTION g_log_lock;

#define MAX_SWITCHES 64
static struct {
  wchar_t name[128];
  wchar_t value[512];
  int has_value;
} g_switches[MAX_SWITCHES];
static int g_switch_count;

static const char* const kDefaultSwitches[] = {
    "single-process",
    "in-process-gpu",
    "disable-gpu",
    "disable-gpu-compositing",
    "no-sandbox",
    "no-zygote",
    "disable-extensions",
    "enable-features=NetworkServiceInProcess",
    NULL,
};

/* ---- Logging ---- */

static void shim_log(const char* fmt, ...) {
  wchar_t path[MAX_PATH + 32];
  _snwprintf(path, MAX_PATH + 31, L"%lscef_shim.log", g_dir);
  path[MAX_PATH + 31] = 0;
  char line[6000];
  SYSTEMTIME t;
  GetLocalTime(&t);
  int n = wsprintfA(line, "%02d:%02d:%02d.%03d [pid %lu tid %lu] ", t.wHour,
                    t.wMinute, t.wSecond, t.wMilliseconds,
                    GetCurrentProcessId(), GetCurrentThreadId());
  va_list ap;
  va_start(ap, fmt);
  int m = _vsnprintf(line + n, sizeof(line) - n - 2, fmt, ap);
  va_end(ap);
  if (m < 0) m = (int)strlen(line + n);
  n += m;
  line[n++] = '\r';
  line[n++] = '\n';
  EnterCriticalSection(&g_log_lock);
  append_file(path, line, n);
  LeaveCriticalSection(&g_log_lock);
}

static void log_cef_string(const char* label, const cef_string_t* s) {
  char buf[4096];
  if (!s || !s->str) {
    shim_log("%s: (empty)", label);
    return;
  }
  int n = WideCharToMultiByte(CP_UTF8, 0, (const wchar_t*)s->str,
                              (int)s->length, buf, sizeof(buf) - 1, NULL, NULL);
  buf[n > 0 ? n : 0] = 0;
  shim_log("%s: %s", label, buf);
}

/* ---- Switch list ---- */

static void add_switch_utf8(const char* line) {
  if (g_switch_count >= MAX_SWITCHES) return;
  while (*line == ' ' || *line == '\t' || *line == '-') line++;
  if (!*line || *line == '#') return;
  char tmp[700];
  strncpy(tmp, line, sizeof(tmp) - 1);
  tmp[sizeof(tmp) - 1] = 0;
  char* end = tmp + strlen(tmp);
  while (end > tmp && (end[-1] == '\r' || end[-1] == '\n' || end[-1] == ' ' ||
                       end[-1] == '\t'))
    *--end = 0;
  if (!*tmp) return;
  char* eq = strchr(tmp, '=');
  int idx = g_switch_count;
  if (eq) {
    *eq = 0;
    MultiByteToWideChar(CP_UTF8, 0, eq + 1, -1, g_switches[idx].value, 511);
    g_switches[idx].has_value = 1;
  }
  MultiByteToWideChar(CP_UTF8, 0, tmp, -1, g_switches[idx].name, 127);
  g_switch_count++;
}

static void load_switches(void) {
  wchar_t path[MAX_PATH + 32];
  _snwprintf(path, MAX_PATH + 31, L"%lscef_shim_switches.txt", g_dir);
  path[MAX_PATH + 31] = 0;
  HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  if (h != INVALID_HANDLE_VALUE) {
    static char data[16384];
    DWORD got = 0;
    ReadFile(h, data, sizeof(data) - 1, &got, NULL);
    CloseHandle(h);
    data[got] = 0;
    char* line = data;
    while (line && *line) {
      char* next = strchr(line, '\n');
      if (next) *next++ = 0;
      add_switch_utf8(line);
      line = next;
    }
    shim_log("Read %d switches from cef_shim_switches.txt", g_switch_count);
  } else {
    for (int i = 0; kDefaultSwitches[i]; i++) add_switch_utf8(kDefaultSwitches[i]);
    shim_log("cef_shim_switches.txt not found; using %d built-in switches",
             g_switch_count);
  }
}

/* ---- Command-line helpers ---- */

static int in_real_cef(const void* fn) {
  if (!g_real || !fn) return 0;
  IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)g_real;
  IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)((char*)g_real + dos->e_lfanew);
  char* lo = (char*)g_real;
  char* hi = lo + nt->OptionalHeader.SizeOfImage;
  return (const char*)fn >= lo && (const char*)fn < hi;
}

static cef_fn cl_method(void* command_line, int index) {
  cef_fn* table = (cef_fn*)((char*)command_line + sizeof(size_t));
  return table[g_base_callbacks + index];
}

static void log_command_line(const char* label, void* command_line) {
  cl_get_string_fn get =
      (cl_get_string_fn)cl_method(command_line, CL_GET_COMMAND_LINE_STRING);
  cef_string_userfree_t s = get(command_line);
  log_cef_string(label, s);
  if (s && g_userfree_free) g_userfree_free(s);
}

static void make_cef_string(cef_string_t* out, const wchar_t* w) {
  out->str = (char16*)w;
  out->length = wcslen(w);
  out->dtor = NULL;
}

/* Replaces cef_app_t.on_before_command_line_processing. */
static void on_before_cl_hook(void* self, const cef_string_t* process_type,
                              void* command_line) {
  /* Edit first: the game's handler releases this cef_command_line_t when it returns. */
  int browser = !process_type || !process_type->str || process_type->length == 0;
  if (!command_line || !browser) {
    if (g_orig_on_before_cl) g_orig_on_before_cl(self, process_type, command_line);
    return;
  }
  log_command_line("Command line from the game", command_line);
  cl_append_switch_fn add =
      (cl_append_switch_fn)cl_method(command_line, CL_APPEND_SWITCH);
  cl_append_switch_value_fn add_value = (cl_append_switch_value_fn)cl_method(
      command_line, CL_APPEND_SWITCH_WITH_VALUE);
  if (!in_real_cef(add) || !in_real_cef(add_value)) {
    shim_log("These are not functions of libcef_real.dll: switches NOT added");
    if (g_orig_on_before_cl) g_orig_on_before_cl(self, process_type, command_line);
    return;
  }
  for (int i = 0; i < g_switch_count; i++) {
    cef_string_t name, value;
    make_cef_string(&name, g_switches[i].name);
    if (g_switches[i].has_value) {
      make_cef_string(&value, g_switches[i].value);
      add_value(command_line, &name, &value);
    } else {
      add(command_line, &name);
    }
  }
  log_command_line("Command line after our switches", command_line);
  if (g_orig_on_before_cl) g_orig_on_before_cl(self, process_type, command_line);
}

/* ---- Crash reporting: log faults with the module and offset ---- */

static LONG g_fault_logs;
static LONG CALLBACK fault_logger(EXCEPTION_POINTERS* info) {
  DWORD code = info->ExceptionRecord->ExceptionCode;
  if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
      code != EXCEPTION_STACK_OVERFLOW && code != EXCEPTION_PRIV_INSTRUCTION &&
      code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != 0x80000003 /* breakpoint */ &&
      code != 0xC0000409 /* fail fast */ && code != 0xC0000374 /* heap */)
    return EXCEPTION_CONTINUE_SEARCH;
  if (InterlockedIncrement(&g_fault_logs) > 20) return EXCEPTION_CONTINUE_SEARCH;
  void* addr = info->ExceptionRecord->ExceptionAddress;
  HMODULE mod = NULL;
  char name[MAX_PATH] = "?";
  GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                         GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     (LPCSTR)addr, &mod);
  if (mod) GetModuleFileNameA(mod, name, sizeof(name));
  const char* base = strrchr(name, '\\');
  base = base ? base + 1 : name;
  ULONG_PTR p0 = info->ExceptionRecord->NumberParameters > 0 ? info->ExceptionRecord->ExceptionInformation[0] : 0;
  ULONG_PTR p1 = info->ExceptionRecord->NumberParameters > 1 ? info->ExceptionRecord->ExceptionInformation[1] : 0;
  shim_log("EXCEPTION 0x%08lx at %p = %s+0x%I64x (info %I64u, address %p)", code, addr,
           base, (ULONGLONG)((char*)addr - (char*)mod),
           (ULONGLONG)p0, (void*)p1);
  return EXCEPTION_CONTINUE_SEARCH;
}

/* ---- DevTools forwarder ----
 * Chromium's remote-debugging-port only listens on 127.0.0.1, so the PS5's
 * debug port can't be reached from a laptop. When that switch is set, we relay
 * <port>+1 on every interface to it, so the sign-in page can be filled from a
 * laptop browser. */

typedef struct {
  SOCKET s[2];
  LONG refs;
} link_t;

static void pump(link_t* l, int from) {
  char buf[16384];
  int n;
  while ((n = recv(l->s[from], buf, sizeof(buf), 0)) > 0)
    if (send(l->s[!from], buf, n, 0) <= 0) break;
  shutdown(l->s[!from], SD_SEND);
  if (InterlockedDecrement(&l->refs) == 0) {
    closesocket(l->s[0]);
    closesocket(l->s[1]);
    HeapFree(GetProcessHeap(), 0, l);
  }
}
static DWORD WINAPI pump_to_cef(LPVOID l) { pump(l, 0); return 0; }
static DWORD WINAPI pump_from_cef(LPVOID l) { pump(l, 1); return 0; }

static DWORD WINAPI forwarder(LPVOID port_ptr) {
  int port = (int)(INT_PTR)port_ptr;
  WSADATA wsa;
  WSAStartup(MAKEWORD(2, 2), &wsa);
  struct sockaddr_in any = {0}, cef = {0};
  any.sin_family = cef.sin_family = AF_INET;
  any.sin_addr.s_addr = htonl(INADDR_ANY);
  any.sin_port = htons((u_short)(port + 1));
  cef.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  cef.sin_port = htons((u_short)port);
  SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (bind(ls, (struct sockaddr*)&any, sizeof(any)) || listen(ls, 8)) {
    shim_log("DevTools relay: can't listen on port %d (error %d)", port + 1,
             WSAGetLastError());
    return 0;
  }
  shim_log("DevTools relay: open the console's IP on port %d from a laptop", port + 1);
  for (;;) {
    SOCKET c = accept(ls, NULL, NULL);
    if (c == INVALID_SOCKET) continue;
    SOCKET u = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (connect(u, (struct sockaddr*)&cef, sizeof(cef))) {
      shim_log("DevTools relay: CEF port %d not answering (error %d)", port,
               WSAGetLastError());
      closesocket(c);
      closesocket(u);
      continue;
    }
    link_t* l = HeapAlloc(GetProcessHeap(), 0, sizeof(*l));
    l->s[0] = c;
    l->s[1] = u;
    l->refs = 2;
    CloseHandle(CreateThread(NULL, 0, pump_to_cef, l, 0, NULL));
    CloseHandle(CreateThread(NULL, 0, pump_from_cef, l, 0, NULL));
  }
}

static void start_forwarder_if_asked(void) {
  for (int i = 0; i < g_switch_count; i++)
    if (g_switches[i].has_value &&
        !wcscmp(g_switches[i].name, L"remote-debugging-port")) {
      int port = _wtoi(g_switches[i].value);
      if (port > 0 && port < 65535)
        CloseHandle(CreateThread(NULL, 0, forwarder, (LPVOID)(INT_PTR)port, 0, NULL));
    }
}

/* ---- Exports ---- */

__declspec(dllexport) int cef_initialize(const void* args, const void* settings,
                                         void* app, void* sandbox_info) {
  shim_log("cef_initialize called");
  AddVectoredExceptionHandler(1, fault_logger);
  if (!g_real) {
    shim_log("libcef_real.dll is not loaded: cannot continue");
    return 0;
  }
  cef_initialize_fn real =
      (cef_initialize_fn)GetProcAddress(g_real, "cef_initialize");
  g_userfree_free =
      (cef_userfree_free_fn)GetProcAddress(g_real, "cef_string_userfree_utf16_free");
  cef_version_info_fn ver =
      (cef_version_info_fn)GetProcAddress(g_real, "cef_version_info");
  if (ver)
    shim_log("Real CEF %d (commit %d), Chromium %d.%d.%d.%d", ver(0), ver(1),
             ver(2), ver(3), ver(4), ver(5));
  if (!real) {
    shim_log("libcef_real.dll has no cef_initialize");
    return 0;
  }

  if (app) {
    size_t app_size = *(size_t*)app;
    size_t slots = app_size / sizeof(cef_fn);
    /* slots = 1 (size) + base callbacks + 5 app methods */
    if (slots == 1 + 3 + APP_METHODS)
      g_base_callbacks = 3;
    else if (slots == 1 + 4 + APP_METHODS)
      g_base_callbacks = 4;
    else
      shim_log("Unexpected cef_app_t size %Iu; assuming 4 base callbacks", app_size);
    shim_log("cef_app_t size %Iu, %Iu base callbacks", app_size, g_base_callbacks);

    cef_fn* slot = (cef_fn*)((char*)app + sizeof(size_t)) + g_base_callbacks;
    g_orig_on_before_cl = (on_before_cl_fn)slot[0];
    DWORD old;
    VirtualProtect(slot, sizeof(cef_fn), PAGE_READWRITE, &old);
    slot[0] = (cef_fn)on_before_cl_hook;
    VirtualProtect(slot, sizeof(cef_fn), old, &old);
  } else {
    shim_log("The game passed no cef_app_t: switches can't be added");
  }

  int result = real(args, settings, app, sandbox_info);
  if (result) start_forwarder_if_asked();
  shim_log("cef_initialize returned %d", result);
  if (g_fault_logs < 15) g_fault_logs = 15; /* keep only a few after start-up */
  return result;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
  (void)reserved;
  if (reason != DLL_PROCESS_ATTACH) return TRUE;
  DisableThreadLibraryCalls(instance);
  InitializeCriticalSection(&g_log_lock);
  g_self = instance;

  GetModuleFileNameW(instance, g_dir, MAX_PATH);
  wchar_t* slash = wcsrchr(g_dir, L'\\');
  if (!slash) slash = wcsrchr(g_dir, L'/');
  if (slash) slash[1] = 0; else g_dir[0] = 0;

  wchar_t exe[MAX_PATH];
  GetModuleFileNameW(NULL, exe, MAX_PATH);
  char exe8[MAX_PATH * 3];
  WideCharToMultiByte(CP_UTF8, 0, exe, -1, exe8, sizeof(exe8), NULL, NULL);
  shim_log("---- cef-single-process-shim loaded into %s", exe8);

  wchar_t real_path[MAX_PATH + 32];
  _snwprintf(real_path, MAX_PATH + 31, L"%lslibcef_real.dll", g_dir);
  real_path[MAX_PATH + 31] = 0;
  g_real = LoadLibraryExW(real_path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
  if (g_real) {
    shim_log("Loaded libcef_real.dll");
  } else {
    DWORD err = GetLastError();
    DWORD attrs = GetFileAttributesW(real_path);
    shim_log("Could not load libcef_real.dll (error %lu). The file %s.", err,
             attrs == INVALID_FILE_ATTRIBUTES ? "does NOT exist (or can't be seen)"
                                              : "exists, so a DLL it needs is missing or unreadable");
    char dir8[MAX_PATH * 3];
    WideCharToMultiByte(CP_UTF8, 0, g_dir, -1, dir8, sizeof(dir8), NULL, NULL);
    shim_log("Files in %s:", dir8);
    wchar_t pattern[MAX_PATH + 8];
    _snwprintf(pattern, MAX_PATH + 7, L"%ls*", g_dir);
    pattern[MAX_PATH + 7] = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h != INVALID_HANDLE_VALUE) {
      do {
        char name8[MAX_PATH * 3];
        WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, name8, sizeof(name8), NULL, NULL);
        shim_log("    %s  (%lu bytes)", name8, fd.nFileSizeLow);
      } while (FindNextFileW(h, &fd));
      FindClose(h);
    }
  }

  load_switches();
  return TRUE;
}
