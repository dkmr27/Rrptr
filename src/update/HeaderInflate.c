// The boot part's unpacker, for looking at the header of a stored image. That is
// its first 256 bytes, so a small window does.
#if defined(RRPTR_IMAGE_AT)
	#define INFLATE_WINDOW 256u
	#include "../../boot/inflate.c"
#endif
