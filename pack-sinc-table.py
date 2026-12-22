"""Pack the best sinc table of libsamplerate without loss.

Usage: python3 pack-sinc-table.py SOURCE/src

The table is smooth, so each value differs from the parabola through the three
before it only in its last bits. The header keeps these differences, a tenth of
the size, and computes the same floats when the first converter is made.
"""

import pathlib
import re
import struct
import sys

BLOCK = 64
MARK = "ziran_sinc_table"

DECODER = """
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Packed by pack-sinc-table.py of ziran/audio. */
enum {{ {mark}_count = {count}, {mark}_increment = {increment} }} ;
static const unsigned char {mark}_bytes [{size}] = {{
{data}
}} ;
static float *{mark}_values ;

static uint32_t {mark}_bits (uint32_t *at, int count)
{{	uint32_t value = 0 ;
	for (; count > 0 ; count --, (*at) ++)
		value = value << 1 | ({mark}_bytes [*at >> 3] >> (7 - (*at & 7)) & 1) ;
	return value ;
}}

static void {mark}_unpack (void)
{{	float *out = malloc ({mark}_count * sizeof (float)) ;
	uint32_t at = 0 ;
	int shift = 0 ;
	if (!out)
		return ;
	for (int i = 0 ; i < {mark}_count ; i ++)
	{{	if (i % {block} == 0)
			shift = (int) {mark}_bits (&at, 5) ;
		uint32_t code = 0 ;
		while ({mark}_bits (&at, 1))
			code ++ ;
		code = code << shift | {mark}_bits (&at, shift) ;
		/* Products of a float and 3 are exact, so contraction changes nothing. */
		double a = i > 0 ? out [i - 1] : 0, b = i > 1 ? out [i - 2] : 0 ;
		double c = i > 2 ? out [i - 3] : 0 ;
		float guess = (float) (3 * a - 3 * b + c) ;
		int32_t order ;
		memcpy (&order, &guess, sizeof order) ;
		order = order < 0 ? - (order & 0x7fffffff) : order ;
		order += code & 1 ? - (int32_t) (code >> 1) - 1 : (int32_t) (code >> 1) ;
		uint32_t bits = order < 0 ? (uint32_t) - order | 0x80000000u : (uint32_t) order ;
		memcpy (out + i, &bits, sizeof bits) ;
	}}
	{mark}_values = out ;
}}

/* The table stays for the life of the process, or is NULL without memory. */
static const float *{mark} (void)
{{	static pthread_once_t once = PTHREAD_ONCE_INIT ;
	pthread_once (&once, {mark}_unpack) ;
	return {mark}_values ;
}}
"""


def order(value):
    bits = struct.unpack("<i", struct.pack("<f", value))[0]
    return -(bits & 0x7FFFFFFF) if bits < 0 else bits


def pack(values):
    codes = []
    for i in range(len(values)):
        a, b, c = (values[i - k] if i >= k else 0.0 for k in (1, 2, 3))
        difference = order(values[i]) - order(3 * a - 3 * b + c)
        codes.append(-2 * difference - 1 if difference < 0 else 2 * difference)
    out = []
    for start in range(0, len(codes), BLOCK):
        block = codes[start : start + BLOCK]
        shift = min(range(31), key=lambda s: sum((v >> s) + 1 + s for v in block))
        out.append(f"{shift:05b}")
        for v in block:
            out.append("1" * (v >> shift) + "0")
            if shift:
                out.append(f"{v & (1 << shift) - 1:0{shift}b}")
    bits = "".join(out)
    bits += "0" * (-len(bits) % 8)
    return int(bits, 2).to_bytes(len(bits) // 8, "big")


def main():
    source = pathlib.Path(sys.argv[1])
    header, user = source / "high_qual_coeffs.h", source / "src_sinc.c"
    text, code = header.read_text(), user.read_text()
    if MARK not in text:
        body = text[text.index("slow_high_qual_coeffs =") :]
        increment = int(re.search(r"\{\s*(\d+)\s*,", body)[1])
        numbers = re.findall(r"[-+]?\d+\.\d+(?:e[-+]\d+)?", body)
        count = int(re.search(r"coeffs \[(\d+)\]", text)[1])
        if len(numbers) != count:
            sys.exit(f"{header}: expected {count} coefficients, found {len(numbers)}")
        values = [struct.unpack("<f", struct.pack("<f", float(n)))[0] for n in numbers]
        data = pack(values)
        lines = [",".join(map(str, data[i : i + 24])) for i in range(0, len(data), 24)]
        packed = DECODER.format(
            mark=MARK,
            count=count,
            increment=increment,
            size=len(data),
            data=",\n".join(lines),
            block=BLOCK,
        )
        notice = text[: text.index("#ifdef _MSC_VER")]
        header.write_text(notice + packed)
    if MARK not in code:
        for old, new in (
            (
                "priv->coeffs = slow_high_qual_coeffs.coeffs ;",
                f"priv->coeffs = {MARK} () ;\n"
                "\t\t\tif (!priv->coeffs)\n"
                "\t\t\t{\tfree (priv) ;\n"
                "\t\t\t\treturn NULL ;\n"
                "\t\t\t}",
            ),
            ("ARRAY_LEN (slow_high_qual_coeffs.coeffs)", f"{MARK}_count"),
            ("slow_high_qual_coeffs.increment", f"{MARK}_increment"),
        ):
            if code.count(old) != 1:
                sys.exit(f"{user}: expected one {old!r}")
            code = code.replace(old, new)
        user.write_text(code)


main()
