#include <LzmaTools.h>
#include <LzmaDec.h>

#include <string.h>
#include <common/bl_common.h>
#include <common/debug.h>
#include <lib/utils.h>

#define LZMA_PROPERTIES_OFFSET		0
#define LZMA_SIZE_OFFSET		LZMA_PROPS_SIZE
#define LZMA_DATA_OFFSET		(LZMA_SIZE_OFFSET + sizeof(uint64_t))

#define MAX_SIZE			0x580000
/* xz --format=lzma stores this sentinel when the uncompressed size is unknown,
 * whereas legacy lzma-standalone stores the actual 64-bit size. */
#define LZMA_SIZE_UNKNOWN		0xFFFFFFFFFFFFFFFFULL
#define ZALLOC_ALIGNMENT		sizeof(void *)

#ifdef LZMA_DEBUG
#define lzma_debug(fmt, ...)	printf("[LZMA] " fmt, ##__VA_ARGS__)
#else
#define lzma_debug(fmt, ...)	((void)0)
#endif

static uintptr_t zalloc_start;
static uintptr_t zalloc_end;
static uintptr_t zalloc_current;

static void *MyAlloc(size_t size)
{
	uintptr_t p, p_end;

	p = round_up(zalloc_current, ZALLOC_ALIGNMENT);
	p_end = p + size;

	if (p_end > zalloc_end)
		return NULL;

	memset((void *)p, 0, size);
	zalloc_current = p_end;

	return (void *)p;
}

static void MyFree(void *address)
{
	(void)address;
}

static void *SzAlloc(void *p, size_t size)
{
	(void)p;
	return MyAlloc(size);
}

static void SzFree(void *p, void *address)
{
	(void)p;
	MyFree(address);
}

#ifdef LZMA_DEBUG
static void lzma_debug_dump(uintptr_t in_stream, size_t length,
			    uintptr_t out_stream, size_t uncompressed_size,
			    uintptr_t work_buf, size_t work_len)
{
	const unsigned char *s = (const unsigned char *)in_stream;
	unsigned int sum = 0;
	size_t k;

	lzma_debug("in=0x%lx len=0x%zx out=0x%lx maxsz=0x%zx work=0x%lx worklen=0x%zx\n",
		   in_stream, length, out_stream, uncompressed_size,
		   work_buf, work_len);
	lzma_debug("src head=%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
		   s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7], s[8], s[9],
		   s[10], s[11], s[12]);

	/* Checksum of the whole compressed buffer: compare it against the
	 * same sum computed on the host to tell whether the data in the
	 * source memory is intact. */
	for (k = 0; k < length; k++)
		sum += s[k];

	lzma_debug("src sum=0x%08x len=0x%zx\n", sum, length);
	lzma_debug("src[13..28]=%02x %02x %02x %02x %02x %02x %02x %02x "
		   "%02x %02x %02x %02x %02x %02x %02x %02x\n",
		   s[13], s[14], s[15], s[16], s[17], s[18], s[19], s[20],
		   s[21], s[22], s[23], s[24], s[25], s[26], s[27], s[28]);

	/* Verify the destination buffer is writable and reads back. Byte and
	 * word accesses are checked separately: with the MMU off this SoC's
	 * DRAM port only corrupts the narrow ones. */
	{
		volatile unsigned char *o = (volatile unsigned char *)out_stream;
		volatile unsigned int *ow = (volatile unsigned int *)out_stream;
		unsigned int j;

		for (j = 0; j < 8; j++)
			o[j] = (unsigned char)(0x5a + j);
		lzma_debug("dst byte test=%02x %02x %02x %02x %02x %02x %02x %02x "
			   "(expect 5a 5b 5c 5d 5e 5f 60 61)\n",
			   o[0], o[1], o[2], o[3], o[4], o[5], o[6], o[7]);

		ow[0] = 0x11223344u;
		ow[1] = 0x55667788u;
		lzma_debug("dst word test=0x%08x 0x%08x (expect 11223344 55667788)\n",
			   ow[0], ow[1]);
	}

	/* Probability table is UInt16[] allocated from work_buf. */
	{
		volatile unsigned short *w = (volatile unsigned short *)work_buf;

		w[0] = 0x55aa;
		w[1] = 0x1234;
		lzma_debug("work rw test=0x%04x 0x%04x (expect 55aa 1234)\n",
			   w[0], w[1]);
	}
}
#else
#define lzma_debug_dump(...)	((void)0)
#endif

/* Decode the 8-byte LZMA-Alone size field into the decoder output limit. */
static int lzma_decode_limit(const unsigned char *src, size_t uncompressed_size,
			     SizeT *out_processed)
{
	uint64_t header_size = 0;
	int i;

	for (i = 0; i < 8; i++)
		header_size |= ((uint64_t)src[LZMA_SIZE_OFFSET + i]) << (i * 8);

	if (header_size == LZMA_SIZE_UNKNOWN) {
		lzma_debug("xz --format=lzma stream\n");
		/* Bound decompression by the caller's destination capacity. */
		*out_processed = (uncompressed_size != 0 &&
				  uncompressed_size < MAX_SIZE) ?
				 uncompressed_size : MAX_SIZE;
		return 0;
	}

	if ((header_size >> 32) != 0 || header_size > MAX_SIZE) {
		lzma_debug("CHECK FAIL header_size=0x%llx max=0x%x\n",
			   (unsigned long long)header_size, MAX_SIZE);
		return -1;
	}

	*out_processed = (SizeT)header_size;
	return 0;
}

int lzmaBuffToBuffDecompress(uintptr_t *inStream, size_t length,
			     uintptr_t *outStream, size_t uncompressedSize,
			     uintptr_t work_buf, size_t work_len)
{
	const unsigned char *src = (const unsigned char *)*inStream;
	ISzAlloc g_Alloc;
	SizeT outProcessed = 0;
	SizeT compressedSize = (length > LZMA_PROPS_SIZE) ?
			       (SizeT)(length - LZMA_PROPS_SIZE) : 0;
	ELzmaStatus state;
	int res;

	zalloc_start = work_buf;
	zalloc_end = work_buf + work_len;
	zalloc_current = zalloc_start;

	lzma_debug_dump(*inStream, length, *outStream, uncompressedSize,
			work_buf, work_len);

	lzma_debug("Image address............... 0x%lx\n", *inStream);
	lzma_debug("Properties address.......... 0x%lx\n",
		   *inStream + LZMA_PROPERTIES_OFFSET);
	lzma_debug("Uncompressed size address... 0x%lx\n",
		   *inStream + LZMA_SIZE_OFFSET);
	lzma_debug("Compressed data address..... 0x%lx\n",
		   *inStream + LZMA_DATA_OFFSET);
	lzma_debug("Destination address......... 0x%lx\n", *outStream);
	lzma_debug("Compressed size............. 0x%zx\n", compressedSize);
	memset(&state, 0, sizeof(state));

	if (lzma_decode_limit(src, uncompressedSize, &outProcessed) != 0)
		return SZ_ERROR_DATA;

	lzma_debug("Uncompressed size limit..... 0x%zx\n", outProcessed);
	lzma_debug(">> LzmaDecode dst=0x%lx work=0x%lx worklen=0x%zx outSize=0x%zx\n",
		   (unsigned long)*outStream, (unsigned long)work_buf,
		   work_len, outProcessed);

	g_Alloc.Alloc = SzAlloc;
	g_Alloc.Free = SzFree;

	res = LzmaDecode((Byte *)*outStream, &outProcessed,
			 src + LZMA_DATA_OFFSET, &compressedSize,
			 src, LZMA_PROPS_SIZE, LZMA_FINISH_END, &state, &g_Alloc);
	lzma_debug("Uncompressed ............... 0x%zx\n", outProcessed);
#ifdef LZMA_DEBUG
	{
		unsigned int *p = (unsigned int *)*outStream;

		lzma_debug("decompressed data=> 0x%x-0x%x-0x%x-0x%x\n",
			   p[0], p[1], p[2], p[3]);
	}
#endif

	if (res != SZ_OK)
		ERROR("LZMA decode failed: res=%d state=%d\n", res, state);
	lzma_debug("res=%d state=%d outProcessed=0x%zx compressedUsed=0x%zx\n",
		   res, state, outProcessed, compressedSize);

	*outStream = round_up(*outStream + outProcessed, sizeof(uintptr_t));
	return res;
}
