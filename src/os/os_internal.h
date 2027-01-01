#ifndef OS_INTERNAL_H
#define OS_INTERNAL_H
#include <stdlib.h>
#include <string.h>
#include "os_pe.h"
OsErr osFail(OsDiag *, OsErr, uint64_t at, uint64_t aux, const char *fmt, ...) __attribute__((format(printf, 5, 6)));
OsErr osOkay(OsDiag *);
static inline uint16_t rd16(const void *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static inline uint32_t rd32(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint64_t rd64(const void *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static inline uint64_t up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }
static inline int pow2(uint64_t v) { return v && !(v & (v - 1)); }
OsErr osRelocApply(const OsMemOps *, const OsModule *, OsDiag *); // the table has been scanned
OsErr osGuestRead(const OsMemOps *, uint64_t va, void *, uint64_t bytes, OsDiag *);
OsErr osGuestWriteSpan(const OsMemOps *, uint64_t va, const void *, uint64_t bytes, OsDiag *);
OsErr osGuestWrite(const OsMemOps *, uint64_t va, const void *, uint64_t bytes, OsDiag *); // NULL source: zeros
OsErr osTlsAssignSlots(OsSpace *, uint32_t limit, OsDiag *);
OsErr osTlsRegion(OsSpace *, uint64_t bytes, uint64_t *at, int late, OsDiag *);
int osExecutable(const OsImage *, uint32_t rva);
int osNameEq(const char *a, const char *b);
#endif
