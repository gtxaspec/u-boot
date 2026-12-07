// SPDX-License-Identifier: GPL-2.0+
/*
 * Unit test for adler32(): against the plain definition, so that a faster
 * implementation (ZLIB_ADLER32_BY_WORD) must give the same result
 */

#include <malloc.h>
#include <linux/sizes.h>
#include <test/lib.h>
#include <test/ut.h>
#include <u-boot/zlib.h>

#define ADLER32_TEST_LEN	(SZ_256K + 8)

/* the plain definition, with the modulo after every byte */
static u32 adler32_plain(u32 adler, const u8 *p, size_t len)
{
	u32 a = adler & 0xffff, b = adler >> 16;

	while (len--) {
		a = (a + *p++) % 65521;
		b = (b + a) % 65521;
	}
	return (b << 16) | a;
}

static void adler32_test_fill(u8 *buf, size_t len, u32 seed)
{
	while (len--) {
		seed = seed * 1103515245 + 12345;
		*buf++ = seed >> 16;
	}
}

static int adler32_test_one(struct unit_test_state *uts, const u8 *p,
			    size_t len)
{
	ut_asserteq(adler32_plain(1, p, len), adler32(1, p, len));
	ut_asserteq(adler32_plain(0xfff0abcd, p, len),
		    adler32(0xfff0abcd, p, len));

	return 0;
}

static int lib_adler32(struct unit_test_state *uts)
{
	static const size_t lens[] = { 5503, 5504, 5551, 5552, 5553, 11104,
				       11105, 65539, SZ_256K };
	u8 *buf;
	size_t n, i;
	int al;

	ut_asserteq(0x11e60398, adler32(1, (const u8 *)"Wikipedia", 9));

	buf = malloc(ADLER32_TEST_LEN);
	ut_assertnonnull(buf);
	adler32_test_fill(buf, ADLER32_TEST_LEN, 1);

	/* every length up to 300 at every alignment */
	for (al = 0; al < 4; al++)
		for (n = 0; n <= 300; n++)
			ut_assertok(adler32_test_one(uts, buf + al + n, n));
	for (al = 0; al < 4; al++)
		for (i = 0; i < ARRAY_SIZE(lens); i++)
			ut_assertok(adler32_test_one(uts, buf + al, lens[i]));

	/* a checksum calculated in two parts, split at an odd offset */
	ut_asserteq(adler32(1, buf, 70001),
		    adler32(adler32(1, buf, 333), buf + 333, 70001 - 333));

	/* all ones: the largest lane sums */
	memset(buf, 0xff, ADLER32_TEST_LEN);
	ut_assertok(adler32_test_one(uts, buf, ADLER32_TEST_LEN));

	free(buf);

	return 0;
}
LIB_TEST(lib_adler32, 0);
