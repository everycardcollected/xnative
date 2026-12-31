// The load of the game's graphics preset section. The in-game menu's choices that need a start go in there.
// What the game does. Its settings manager keeps a map from a key to a section of the data file platform:/data/settings/presets.zmt, one section a
// machine: 0xdeadbeef Lockhart (Series S), 0xbeefbabe Anaconda (Series X), 0xcafed00d Prospero, 0xcafebabe Trinity, 0x7c3f7b63 and 0xc352a563 without
// a known name. +0x5b56420 fills a copy of the settings (0x6f8 bytes on its stack) with the defaults and calls +0x5b56b90 (manager in rcx, the copy
// in rdx), a stub that jumps to +0x5b56bc0. That function asks the platform number, stores the key at +0x6f0 of the copy (0xbeefbabe for 2, else
// 0xdeadbeef) and jumps on to +0x1d704f0 (manager, key, copy), which looks the key up and lets the data reader +0x4079490 load the section over the
// copy. It returns 0 when the map has no section for the key, else what the data reader returned. Then +0x1d70c40 applies the copy.
// The menu's thunk stands in place of the stub at +0x5b56b90 and calls the game's own +0x5b56bc0 with the game's arguments. Before it is armed the
// stub, the call of it and the 56 bytes of +0x5b56bc0 are compared with the bytes expected here; if one differs nothing is armed and the log says so.
#ifndef XN_LOOK_PRESET_H
#define XN_LOOK_PRESET_H
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

enum {
  XN_PRESET_CALL = 0x5b56b25,      // in +0x5b56420: call +0x5b56b90, manager in rcx, the settings copy in rdx
  XN_PRESET_STUB = 0x5b56b90,      // jmp +0x5b56bc0: where the menu's thunk stands
  XN_PRESET_FN = 0x5b56bc0,        // asks the platform number, stores the key, jumps to the section lookup +0x1d704f0
  XN_PRESET_FN_BYTES = 56,
  XN_PRESET_PLACE = 0x5b56bcc,     // its call of the platform number: the place of XNATIVE_LOOK_S_GRAPHICS
};
#define XN_PRESET_CALL_CODE "\xe8\x66\x00\x00\x00"   // call +0x5b56b90
#define XN_PRESET_STUB_CODE "\xe9\x2b\x00\x00\x00"   // jmp +0x5b56bc0
// push rsi; push rdi; sub rsp, 0x28; mov rsi, rdx; mov rdi, rcx; call +0x501ad20; cmp eax, 2; mov eax, 0xbeefbabe; mov edx, 0xdeadbeef; mov rcx, rdi;
// mov r8, rsi; cmove edx, eax; mov [rsi + 0x6f0], edx; add rsp, 0x28; pop rdi; pop rsi; jmp +0x1d704f0
#define XN_PRESET_FN_CODE \
  "\x56\x57\x48\x83\xec\x28\x48\x89\xd6\x48\x89\xcf\xe8\x4f\x41\x4c\xff\x83\xf8\x02\xb8\xbe\xba\xef\xbe\xba\xef\xbe\xad\xde\x48\x89\xf9\x49\x89\xf0" \
  "\x0f\x44\xd0\x89\x96\xf0\x06\x00\x00\x48\x83\xc4\x28\x5f\x5e\xe9\xf8\x98\x21\xfc"

// The title's memory by RVA; write must reach code pages. Both return false on failure. (The same shape as XnXbsIo and the title patches' XnTpIo.)
typedef struct {
  void *ctx;
  bool (*read)(void *ctx, uint32_t rva, void *dst, uint32_t n);
  bool (*write)(void *ctx, uint32_t rva, const void *src, uint32_t n);
} XnPresetIo;
// Is the game's code what the thunk relies on. 0: yes; else the address of the first piece that differs. To be asked before anything of
// +0x5b56bc0 is rewritten (XNATIVE_LOOK_S_GRAPHICS rewrites its call).
__attribute__((unused)) static uint32_t xnPresetCheck(const XnPresetIo *io) {
  static const char call[] = XN_PRESET_CALL_CODE, stub[] = XN_PRESET_STUB_CODE, fn[] = XN_PRESET_FN_CODE;
  uint8_t have[XN_PRESET_FN_BYTES];
  _Static_assert(sizeof fn - 1 == XN_PRESET_FN_BYTES && sizeof call - 1 == 5 && sizeof stub - 1 == 5, "the whole pieces");
  _Static_assert(XN_PRESET_PLACE - XN_PRESET_FN == 12, "the call's place in the function");
  if (!io->read(io->ctx, XN_PRESET_CALL, have, 5) || memcmp(have, call, 5)) return XN_PRESET_CALL;
  if (!io->read(io->ctx, XN_PRESET_STUB, have, 5) || memcmp(have, stub, 5)) return XN_PRESET_STUB;
  if (!io->read(io->ctx, XN_PRESET_FN, have, XN_PRESET_FN_BYTES) || memcmp(have, fn, XN_PRESET_FN_BYTES)) return XN_PRESET_FN;
  return 0;
}
#endif
