#ifndef MEM_PIN_MOCK_H
#define MEM_PIN_MOCK_H
#include "mem.h"
const void *memPagePinRead(Mem *m, uint32_t page, uint32_t off, uint32_t bytes) {
  (void)off; (void)bytes;
  const void *b = memPagePin(m, page);
  return b;
}
#endif
