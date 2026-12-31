// Win64 COM ABI in plain C11: vtable macros, more HRESULT values, GUID comparison.
#ifndef XNATIVE_COM_H
#define XNATIVE_COM_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "xnative_com_base.h"

#ifdef __cplusplus
extern "C" {
#endif

#define XN_SUCCEEDED(hr)        (((HRESULT)(hr)) >= 0)
#define XN_FAILED(hr)           (((HRESULT)(hr)) < 0)

#define XN_HRESULT_FROM_WIN32(x) \
  ((HRESULT)((x) <= 0 ? (x) : (((x) & 0x0000FFFFu) | 0x80070000u)))

#define XN_ERROR_FILE_NOT_FOUND 2u
#define XN_ERROR_ACCESS_DENIED  5u
#define XN_ERROR_HANDLE_EOF     38u

static inline int xnGuidEqual(REFIID a, REFIID b) {
  if (!a || !b) return 0;
  return memcmp(a, b, sizeof(GUID)) == 0;
}

// Well-known IID_IUnknown: 00000000-0000-0000-C000-000000000046
static const GUID XN_IID_IUnknown = {
  0x00000000u, 0x0000u, 0x0000u, {0xC0u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x46u}
};

// COM vtable declaration helpers (as in gfx_d3d12.h)
#define XN_M(ret, name, ...) ret (*name)(void *This, __VA_ARGS__);
#define XN_M0(ret, name)     ret (*name)(void *This);
#define XN_VT_UNKNOWN \
  XN_M(HRESULT, QueryInterface, REFIID, void **) \
  XN_M0(ULONG, AddRef) \
  XN_M0(ULONG, Release)

#define XN_VT_SLOT(VtblType, method, idx) \
  _Static_assert(offsetof(VtblType, method) == (size_t)(idx) * sizeof(void *), \
                 #VtblType "." #method " slot mismatch")

typedef struct XnIUnknownVtbl {
  XN_VT_UNKNOWN
} XnIUnknownVtbl;

typedef struct XnIUnknown {
  const XnIUnknownVtbl *v;
} XnIUnknown;

#ifdef __cplusplus
}
#endif

#endif
