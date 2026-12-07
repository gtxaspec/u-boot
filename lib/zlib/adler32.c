/* adler32.c -- compute the Adler-32 checksum of a data stream
 * Copyright (C) 1995-2004 Mark Adler
 * For conditions of distribution and use, see copyright notice in zlib.h
 */

/* @(#) $Id$ */

#define ZLIB_INTERNAL
#include "zlib.h"

#define BASE 65521UL    /* largest prime smaller than 65536 */
#define NMAX 5552
/* NMAX is the largest n such that 255n(n+1)/2 + (n+1)(BASE-1) <= 2^32-1 */

#define DO1(buf,i)  {adler += (buf)[i]; sum2 += adler;}
#define DO2(buf,i)  DO1(buf,i); DO1(buf,i+1);
#define DO4(buf,i)  DO2(buf,i); DO2(buf,i+2);
#define DO8(buf,i)  DO4(buf,i); DO4(buf,i+4);
#define DO16(buf)   DO8(buf,0); DO8(buf,8);

/* use NO_DIVIDE if your processor does not do division in hardware */
#ifdef NO_DIVIDE
#  define MOD(a) \
    do { \
        if (a >= (BASE << 16)) a -= (BASE << 16); \
        if (a >= (BASE << 15)) a -= (BASE << 15); \
        if (a >= (BASE << 14)) a -= (BASE << 14); \
        if (a >= (BASE << 13)) a -= (BASE << 13); \
        if (a >= (BASE << 12)) a -= (BASE << 12); \
        if (a >= (BASE << 11)) a -= (BASE << 11); \
        if (a >= (BASE << 10)) a -= (BASE << 10); \
        if (a >= (BASE << 9)) a -= (BASE << 9); \
        if (a >= (BASE << 8)) a -= (BASE << 8); \
        if (a >= (BASE << 7)) a -= (BASE << 7); \
        if (a >= (BASE << 6)) a -= (BASE << 6); \
        if (a >= (BASE << 5)) a -= (BASE << 5); \
        if (a >= (BASE << 4)) a -= (BASE << 4); \
        if (a >= (BASE << 3)) a -= (BASE << 3); \
        if (a >= (BASE << 2)) a -= (BASE << 2); \
        if (a >= (BASE << 1)) a -= (BASE << 1); \
        if (a >= BASE) a -= BASE; \
    } while (0)
#  define MOD4(a) \
    do { \
        if (a >= (BASE << 4)) a -= (BASE << 4); \
        if (a >= (BASE << 3)) a -= (BASE << 3); \
        if (a >= (BASE << 2)) a -= (BASE << 2); \
        if (a >= (BASE << 1)) a -= (BASE << 1); \
        if (a >= BASE) a -= BASE; \
    } while (0)
#else
#  define MOD(a) a %= BASE
#  define MOD4(a) a %= BASE
#endif

/*
 * 64 bytes at a time, a word at a time, with the same sums as DO16: every
 * word adds its bytes to four 16-bit lanes (e: bytes 0 and 2, o: bytes 1
 * and 3), and pe, po add up the running lane sums. After 16 words a lane
 * is at most 16 * 255 and a running sum at most 136 * 255, so no lane
 * carries into the next. adler then grows by the sum of the 64 bytes, and
 * sum2 by 64 * adler plus every byte times 64 minus its offset, which is
 * 4 * (pe + po) - (o_lo + 2 * e_hi + 3 * o_hi). buf must be word aligned.
 */
#define ADLER_WORD(q) do {                              \
    u32 w = le32_to_cpu(*(const u32 *)(q));             \
    e += w & 0x00ff00ff;                                \
    o += (w >> 8) & 0x00ff00ff;                         \
    pe += e;                                            \
    po += o;                                            \
} while (0)

static noinline void adler32_by_word(unsigned long *adler, unsigned long *sum2,
                                     const Bytef *buf, unsigned int blocks)
{
    unsigned long a = *adler, b = *sum2;
    u32 e, o, pe, po;
    int i;

    while (blocks--) {
        e = 0;
        o = 0;
        pe = 0;
        po = 0;
        /* written out four times: -Os does not unroll */
        for (i = 0; i < 4; i++, buf += 16) {
            ADLER_WORD(buf);
            ADLER_WORD(buf + 4);
            ADLER_WORD(buf + 8);
            ADLER_WORD(buf + 12);
        }
        b += 64 * a + 4 * ((pe & 0xffff) + (pe >> 16) +
                           (po & 0xffff) + (po >> 16)) -
             ((o & 0xffff) + 2 * (e >> 16) + 3 * (o >> 16));
        a += (e & 0xffff) + (e >> 16) + (o & 0xffff) + (o >> 16);
    }
    *adler = a;
    *sum2 = b;
}

/* ========================================================================= */
uLong ZEXPORT adler32(uLong adler, const Bytef *buf, uInt len)
{
    unsigned long sum2;
    unsigned n;

    /* split Adler-32 into component sums */
    sum2 = (adler >> 16) & 0xffff;
    adler &= 0xffff;

    /* in case user likes doing a byte at a time, keep it fast */
    if (len == 1) {
        adler += buf[0];
        if (adler >= BASE)
            adler -= BASE;
        sum2 += adler;
        if (sum2 >= BASE)
            sum2 -= BASE;
        return adler | (sum2 << 16);
    }

    /* initial Adler-32 value (deferred check for len == 1 speed) */
    if (buf == Z_NULL)
        return 1L;

    /* in case short lengths are provided, keep it somewhat fast */
    if (len < 16) {
        while (len--) {
            adler += *buf++;
            sum2 += adler;
        }
        if (adler >= BASE)
            adler -= BASE;
        MOD4(sum2);             /* only added so many BASE's */
        return adler | (sum2 << 16);
    }

    /* do length NMAX blocks -- requires just one modulo operation */
    while (len >= NMAX) {
        len -= NMAX;
        n = NMAX / 16;          /* NMAX is divisible by 16 */
        if (CONFIG_IS_ENABLED(ZLIB_ADLER32_BY_WORD) &&
            !((uintptr_t)buf & 3)) {
            adler32_by_word(&adler, &sum2, buf, NMAX / 64);
            buf += NMAX / 64 * 64;
            n = NMAX % 64 / 16;
        }
        do {
            DO16(buf);          /* 16 sums unrolled */
            buf += 16;
        } while (--n);
        MOD(adler);
        MOD(sum2);
    }

    /* do remaining bytes (less than NMAX, still just one modulo) */
    if (len) {                  /* avoid modulos if none remaining */
        if (CONFIG_IS_ENABLED(ZLIB_ADLER32_BY_WORD) &&
            !((uintptr_t)buf & 3)) {
            adler32_by_word(&adler, &sum2, buf, len / 64);
            buf += len & ~63U;
            len &= 63;
        }
        while (len >= 16) {
            len -= 16;
            DO16(buf);
            buf += 16;
        }
        while (len--) {
            adler += *buf++;
            sum2 += adler;
        }
        MOD(adler);
        MOD(sum2);
    }

    /* return recombined sums */
    return adler | (sum2 << 16);
}
