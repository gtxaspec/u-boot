// SPDX-License-Identifier: GPL-2.0+
/*
 * Unit test for crc32(): against a bit-wise CRC-32, so that a faster
 * implementation (CRC32_SLICE_BY_4) must give the same result
 */

#include <malloc.h>
#include <linux/sizes.h>
#include <test/lib.h>
#include <test/ut.h>
#include <u-boot/crc.h>

#define CRC32_TEST_LEN	(SZ_256K + 8)

/* the plain definition, one bit at a time (no inversion) */
static u32 crc32_bitwise(u32 crc, const u8 *p, size_t len)
{
	int k;

	while (len--) {
		crc ^= *p++;
		for (k = 0; k < 8; k++)
			crc = crc & 1 ? (crc >> 1) ^ 0xedb88320 : crc >> 1;
	}
	return crc;
}

static void crc32_test_fill(u8 *buf, size_t len, u32 seed)
{
	while (len--) {
		seed = seed * 1103515245 + 12345;
		*buf++ = seed >> 16;
	}
}

static int crc32_test_one(struct unit_test_state *uts, const u8 *p,
			  size_t len)
{
	u32 want = ~crc32_bitwise(~0U, p, len);

	ut_asserteq(want, crc32(0, p, len));
	ut_asserteq(crc32_bitwise(0x12345678, p, len),
		    crc32_no_comp(0x12345678, p, len));

	return 0;
}

static int lib_crc32(struct unit_test_state *uts)
{
	static const size_t lens[] = { 1021, 4096, 4099, 65536, 65539,
				       SZ_256K };
	u8 *buf;
	size_t n, i;
	int al;

	ut_asserteq(0xcbf43926, crc32(0, (const u8 *)"123456789", 9));
	ut_asserteq(0, crc32(0, NULL, 0));

	buf = malloc(CRC32_TEST_LEN);
	ut_assertnonnull(buf);
	crc32_test_fill(buf, CRC32_TEST_LEN, 1);

	/* every length up to 300 at every alignment */
	for (al = 0; al < 4; al++)
		for (n = 0; n <= 300; n++)
			ut_assertok(crc32_test_one(uts, buf + al + n, n));
	for (al = 0; al < 4; al++)
		for (i = 0; i < ARRAY_SIZE(lens); i++)
			ut_assertok(crc32_test_one(uts, buf + al, lens[i]));

	/* a CRC calculated in two parts, split at an odd offset */
	ut_asserteq(crc32(0, buf + 1, 70001),
		    crc32(crc32(0, buf + 1, 333), buf + 334, 70001 - 333));

	/* all ones and all zeroes */
	memset(buf, 0xff, CRC32_TEST_LEN);
	ut_assertok(crc32_test_one(uts, buf, CRC32_TEST_LEN));
	memset(buf, 0, CRC32_TEST_LEN);
	ut_assertok(crc32_test_one(uts, buf + 3, CRC32_TEST_LEN - 3));

	free(buf);

	return 0;
}
LIB_TEST(lib_crc32, 0);
