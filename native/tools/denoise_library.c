/* The noise reduction (native/denoise), loaded when the app hands over its path. It stays loaded until the helper quits. */
#include "../core/effects.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

void *(*gv_denoise_new)(const char *model);
void (*gv_denoise_process)(void *d, float *buf, size_t n);
void (*gv_denoise_free)(void *d);

#ifdef _WIN32
/* An absolute path in UTF-8. What the library itself needs only comes from System32, never from the folder it's in. */
static void *load(const char *path) {
  wchar_t wide[MAX_PATH];
  if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, MAX_PATH)) return NULL;
  return (void *)LoadLibraryExW(wide, NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
}
#define SYMBOL(lib, name) ((void *)GetProcAddress((HMODULE)(lib), name))
#else
static void *load(const char *path) { return dlopen(path, RTLD_NOW | RTLD_LOCAL); }
#define SYMBOL(lib, name) dlsym(lib, name)
#endif

int gv_denoise_load(const char *path) {
  if (gv_denoise_new) return 1;
  void *lib = load(path);
  if (!lib) return 0;
  void *make = SYMBOL(lib, "gv_denoise_new"), *process = SYMBOL(lib, "gv_denoise_process"), *drop = SYMBOL(lib, "gv_denoise_free");
  if (!make || !process || !drop) return 0;
  gv_denoise_process = (void (*)(void *, float *, size_t))process;
  gv_denoise_free = (void (*)(void *))drop;
  gv_denoise_new = (void *(*)(const char *))make;
  return 1;
}
