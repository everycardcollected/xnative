// Which part owns a DLL's symbols, and the milestone name of the ones that still trap. A DLL that is among the title's imports and in no source file
// here is nothing but loud traps.
#include "host_int.h"
const struct HostTier host_tiers[] = {
  {"xmem.dll", "xbox-memory", "M3.2 memory"}, {"xg_xs.dll", "xbox-texture", "M3.5 graphics"},
  {"d3d12_xs.dll", "xbox-gpu", "M3.5 graphics"}, {"gameinput.dll", "xbox-input", "M3.8 input"},
  {"xcrdapi.dll", "xbox-dstorage", "M3.6 storage"},
  {"acphal.dll", "xbox-audio-hw", "M3.7 audio"}, {"xapu.dll", "xbox-audio-hw", "M3.7 audio"}, {"chad.dll", "xbox-audio-hw", "M3.7 audio"}, {"xaudio2_9.dll", "xaudio", "M3.7 audio"},
  {"ws2_32.dll", "network", "M3.9 network"}, {"winhttp.dll", "network", "M3.9 network"}, {"crypt32.dll", "network", "M3.9 network"}, {"bcrypt.dll", "crypto", "M3.9 network"},
  {"mfplat.dll", "media", "M3.7 audio/video"}, {"mfreadwrite.dll", "media", "M3.7 audio/video"},
  {"advapi32.dll", "etw-registry", "M3.4 win32"},
  {"ucrt", "ucrt", "M3.3 crt"}, {"vcruntime", "vcruntime", "M3.3 crt"}, {"msvcp", "msvcp140", "M3.3 crt"}, {"kernel32", "win32-core", "M3.4 win32"}, {"user32", "win32-window", "M3.8 input"},
  {NULL, "other", "M3.x"}};
const struct HostTier *hostTierOf(const char *dll) {
  char low[96]; const char *f = hostFamily(dll, low); const struct HostTier *t = host_tiers;
  while (t->family && strcmp(t->family, f)) t++;
  return t;
}
