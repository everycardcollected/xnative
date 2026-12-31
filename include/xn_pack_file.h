// The list of a shader pack. A pack whose ray shaders look an object up by its number in the game's list calls it pack_number.json. A program from before
// RT_PLACES writes another number into the ray scenes: with such a pack it would draw wrong reflections and shadows and say nothing. It asks for
// pack.json, finds none and says so, and its launcher does not offer the pack. Our numbers are written with RT_PLACES on or off.
#ifndef XN_PACK_FILE_H
#define XN_PACK_FILE_H
#include <stdio.h>
#include <sys/stat.h>
#define XN_PACK_NUMBER "pack_number.json"
static inline int xnPackByNumber(const char *dir) {
  char path[1100];
  struct stat st;
  const int n = dir && *dir ? snprintf(path, sizeof path, "%s/" XN_PACK_NUMBER, dir) : -1;
  return n > 0 && (size_t)n < sizeof path && !stat(path, &st);
}
static inline const char *xnPackFile(const char *dir) { return xnPackByNumber(dir) ? XN_PACK_NUMBER : "pack.json"; }
// Its shader cache: beside <cache>-fixed, which stays as older programs know it. Without a pack the game has a folder of its own too: the list of
// finished pipelines in a folder is that of one pack or of none.
static inline const char *xnPackCacheEnd(const char *dir) { return !dir || !*dir ? "-own" : xnPackByNumber(dir) ? "-number" : "-fixed"; }
#endif
