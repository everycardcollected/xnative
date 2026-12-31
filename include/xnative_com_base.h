// The Win32 base types, HRESULT values and GUID that the D3D12 headers and the other COM headers share.
#ifndef XNATIVE_COM_BASE_H
#define XNATIVE_COM_BASE_H
#include <stdint.h>

typedef int32_t HRESULT;
typedef int32_t INT;
#ifndef __OBJC__
typedef int32_t BOOL;
#endif
typedef uint16_t UINT16;
typedef uint32_t UINT, UINT32, ULONG, DWORD;
typedef uint64_t UINT64, SIZE_T;
typedef uint16_t WCHAR;
typedef float FLOAT;
typedef void *HANDLE;

typedef struct XnGuid {
  uint32_t a;
  uint16_t b;
  uint16_t c;
  uint8_t d[8];
} GUID;

typedef const GUID *REFIID;

#define S_OK                    ((HRESULT)0x00000000u)
#define S_FALSE                 ((HRESULT)0x00000001u)
#define E_NOTIMPL               ((HRESULT)0x80004001u)
#define E_NOINTERFACE           ((HRESULT)0x80004002u)
#define E_POINTER               ((HRESULT)0x80004003u)
#define E_FAIL                  ((HRESULT)0x80004005u)
#define E_ACCESSDENIED          ((HRESULT)0x80070005u)
#define E_HANDLE                ((HRESULT)0x80070006u)
#define E_OUTOFMEMORY           ((HRESULT)0x8007000Eu)
#define E_INVALIDARG            ((HRESULT)0x80070057u)

#endif
