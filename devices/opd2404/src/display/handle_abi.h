#pragma once
// QXS-W20 7.0.0.130: verified with AllocateBufferHandle in layout.c.
// Use the display interface definition before any NDK native_window includes.
#include "../../refs/graphics-src/drivers_peripheral/base/buffer_handle.h"
#include <stddef.h>
#ifdef __cplusplus
static_assert(sizeof(BufferHandle)==56 && offsetof(BufferHandle,phyAddr)==40);
static_assert(offsetof(BufferHandle,reserveFds)==48 && offsetof(BufferHandle,reserveInts)==52);
#else
_Static_assert(sizeof(BufferHandle)==56 && offsetof(BufferHandle,reserveInts)==52,"QXS layout");
#endif
