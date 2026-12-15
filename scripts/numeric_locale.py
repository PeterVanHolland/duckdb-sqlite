#!/usr/bin/env python3
"""Runs a test command in a process whose C locale writes numbers with another decimal separator than '.'.

The test binary never calls ``setlocale``, so it always runs in the "C" locale, while an application that
embeds DuckDB can run in the locale of its user. This script:

  * compiles a locale into a temporary directory with ``localedef`` (no root needed),
  * builds a small library that sets ``LC_NUMERIC`` to that locale when a process starts, and
  * runs the command with the library preloaded and ``SQLITE_NUMERIC_LOCALE`` set, so the tests that gate on
    that variable run instead of skipping.

The library ends the process when it cannot set the locale or when the decimal separator of the locale is
'.', and the script fails when no process of the command loaded the library, so the tests do not pass as
they do in the "C" locale. The command has to be the test binary itself, dynamically linked: a wrapper that
drops ``LD_PRELOAD`` and a program that sets its locale again are not noticed. Linux with glibc only. The
library is added behind the entries of ``LD_PRELOAD``: a sanitizer runtime that has to be the first library
must be preloaded by the caller. The script exits with the return code of the command.

Usage:
    numeric_locale.py [--locale NAME] <test-binary> [args...]

NAME (default ``de_DE``) is a locale of glibc: ``de_DE`` has a decimal comma, ``ps_AF`` a decimal separator
of two bytes.
"""

import os
import shlex
import subprocess
import sys
import tempfile

LIBRARY_SOURCE = r"""
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

__attribute__((constructor)) static void SetNumericLocale(void) {
	const char *name = getenv("SQLITE_NUMERIC_LOCALE");
	const char *loaded = getenv("SQLITE_NUMERIC_LOCALE_LOADED");
	if (!name) {
		return;
	}
	if (!setlocale(LC_NUMERIC, name) || strcmp(localeconv()->decimal_point, ".") == 0) {
		fprintf(stderr, "numeric_locale: cannot set LC_NUMERIC to %s, or its decimal separator is '.'\n", name);
		_exit(1);
	}
	// tells the script that a process runs with the locale
	if (loaded) {
		FILE *file = fopen(loaded, "w");
		if (!file) {
			fprintf(stderr, "numeric_locale: cannot write %s\n", loaded);
			_exit(1);
		}
		fclose(file);
	}
}
"""


def fail(message):
    print(f"numeric_locale: {message}", file=sys.stderr)
    sys.exit(1)


def main():
    args = sys.argv[1:]
    name = "de_DE"
    if len(args) >= 2 and args[0] == "--locale":
        name = args[1]
        args = args[2:]
    if not args:
        print(__doc__)
        return 2
    if not sys.platform.startswith("linux"):
        fail("only supported on Linux")
    locale = name + ".UTF-8"
    with tempfile.TemporaryDirectory(prefix="numeric_locale.") as work:
        locale_dir = os.path.join(work, locale)
        try:
            # localedef also returns an error for warnings: the directory tells whether the locale was written
            subprocess.run(
                ["localedef", "-i", name, "-f", "UTF-8", locale_dir],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
        except FileNotFoundError:
            fail("localedef not found")
        if not os.path.isfile(os.path.join(locale_dir, "LC_NUMERIC")):
            fail(f"localedef could not compile {name} (is the package with the locale sources installed?)")
        source = os.path.join(work, "set_locale.c")
        library = os.path.join(work, "set_locale.so")
        with open(source, "w") as f:
            f.write(LIBRARY_SOURCE)
        compiler = shlex.split(os.environ.get("CC", "cc"))
        try:
            built = subprocess.run(compiler + ["-shared", "-fPIC", "-o", library, source]).returncode == 0
        except FileNotFoundError:
            built = False
        if not built:
            fail("could not build the library that sets the locale")
        loaded = os.path.join(work, "loaded")
        env = dict(os.environ)
        env["LOCPATH"] = work
        env["SQLITE_NUMERIC_LOCALE"] = locale
        env["SQLITE_NUMERIC_LOCALE_LOADED"] = loaded
        env["LD_PRELOAD"] = (env["LD_PRELOAD"] + ":" if env.get("LD_PRELOAD") else "") + library
        code = subprocess.run(args, env=env).returncode
        if not os.path.isfile(loaded):
            # the loader skips a library it cannot load (a path with a space, a directory mounted noexec)
            fail("no process of the command loaded the library that sets the locale")
        return code


if __name__ == "__main__":
    sys.exit(main())
