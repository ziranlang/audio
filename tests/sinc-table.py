"""Check that the packed sinc table of libsamplerate holds the original values.

Usage: python3 tests/sinc-table.py libsamplerate-0.2.2.tar.xz
"""

import pathlib
import subprocess
import sys
import tarfile
import tempfile

MODULE = pathlib.Path(__file__).resolve().parent.parent
PROGRAM = """
#include <stdio.h>
#include "packed.h"
typedef float coeff_t ;
#include "original.h"
int main (void)
{	const float *table = ziran_sinc_table () ;
	int count = sizeof slow_high_qual_coeffs.coeffs / sizeof (float) ;
	if (!table || count != ziran_sinc_table_count
		|| slow_high_qual_coeffs.increment != ziran_sinc_table_increment
		|| memcmp (table, slow_high_qual_coeffs.coeffs, count * sizeof (float)))
		return 1 ;
	printf ("sinc table: %d equal values in %zu bytes\\n", count,
		sizeof ziran_sinc_table_bytes) ;
	return 0 ;
}
"""

with tempfile.TemporaryDirectory() as name:
    folder = pathlib.Path(name)
    with tarfile.open(sys.argv[1]) as archive:
        for file in ("high_qual_coeffs.h", "src_sinc.c"):
            member = archive.extractfile(f"libsamplerate-0.2.2/src/{file}")
            (folder / file).write_bytes(member.read())
    (folder / "original.h").write_bytes((folder / "high_qual_coeffs.h").read_bytes())
    pack = [sys.executable, str(MODULE / "pack-sinc-table.py"), name]
    subprocess.run(pack, check=True)
    packed = (folder / "high_qual_coeffs.h").read_bytes(), (folder / "src_sinc.c").read_bytes()
    subprocess.run(pack, check=True)
    assert packed == ((folder / "high_qual_coeffs.h").read_bytes(), (folder / "src_sinc.c").read_bytes())
    (folder / "packed.h").write_bytes(packed[0])
    (folder / "check.c").write_text(PROGRAM)
    for flags in ("-O0", "-O3 -march=native -ffp-contract=fast"):
        command = ["cc", *flags.split(), "check.c", "-o", "check", "-pthread"]
        subprocess.run(command, cwd=folder, check=True)
        subprocess.run(["./check"], cwd=folder, check=True)
