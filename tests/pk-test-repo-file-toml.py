#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
#
# Copyright (C) 2026 Matthias Klumpp <matthias@tenstral.net>

"""Compares the reader for repository files with Python's TOML parser.

The repository file format is a subset of TOML, so whatever our reader
accepts must be valid TOML with exactly the same content. The reader may
reject as much valid TOML as it likes, but it must never accept a text
that a TOML parser rejects or reads differently.

The comparison runs over the test corpus and over a large number of
randomly damaged variants of the valid files. Most of the latter are
rejected for their meaning alone, which is why one of the valid files
consists largely of sections for a backend that does not exist: nothing but
the syntax is checked there, so damaged variants of it tell the most about
the grammar.
"""

import json
import random
import subprocess
import sys
import tempfile
from pathlib import Path

try:
    import tomllib
except ImportError:
    # tomllib is part of Python since 3.11
    sys.exit(77)

INTERESTING = b"\n\"'[]=#\\${}., \t\r*-_/:0123456789"
MUTATIONS_PER_FILE = 1500
# the file of which damaged variants are accepted most often gets more of them
MUTATIONS_FOR_GRAMMAR_FILE = 6000
GRAMMAR_FILE = "grammar.pkgrepo"


def dump(exe, data):
    """Run the reader on data, returns its JSON output or None if it rejects the data."""
    proc = subprocess.run([exe, "--dump"], input=data, capture_output=True, check=False)
    if proc.returncode == 2:
        return None
    if proc.returncode != 0:
        # also the status of a sanitizer that found an error
        raise SystemExit(
            f"reader failed with status {proc.returncode} on:\n{data!r}\n{proc.stderr.decode(errors='replace')}"
        )
    return json.loads(proc.stdout)


def same(a, b):
    """Compare two parsed trees, telling booleans, integers and floats apart."""
    if type(a) is not type(b):
        return False
    if isinstance(a, dict):
        return a.keys() == b.keys() and all(same(a[k], b[k]) for k in a)
    if isinstance(a, list):
        return len(a) == len(b) and all(same(x, y) for x, y in zip(a, b))
    return a == b


def check(exe, data, origin):
    """Compare what the reader and tomllib make of data, returns True if the reader accepts it."""
    ours = dump(exe, data)
    if ours is None:
        return False
    try:
        theirs = tomllib.loads(data.decode("utf-8"))
    except (UnicodeDecodeError, tomllib.TOMLDecodeError) as e:
        raise SystemExit(f"{origin}: accepted, but not valid TOML ({e}):\n{data!r}")
    if not same(ours, theirs):
        raise SystemExit(
            f"{origin}: read differently:\n{data!r}\nreader: {ours!r}\ntomllib: {theirs!r}"
        )
    return True


def mutate(rng, data):
    """Apply one random change to data."""
    data = bytearray(data)
    if not data:
        return bytes(data)
    pos = rng.randrange(len(data))
    byte = rng.choice(INTERESTING) if rng.random() < 0.7 else rng.randrange(256)
    kind = rng.randrange(6)
    if kind == 0:
        data[pos] = byte
    elif kind == 1:
        del data[pos]
    elif kind == 2:
        data.insert(pos, byte)
    elif kind == 3:
        end = min(len(data), pos + rng.randrange(1, 80))
        data[pos:pos] = data[pos:end]
    elif kind == 4:
        # swap two lines, which moves keys between tables
        lines = bytes(data).split(b"\n")
        a, b = rng.randrange(len(lines)), rng.randrange(len(lines))
        lines[a], lines[b] = lines[b], lines[a]
        data = bytearray(b"\n".join(lines))
    else:
        del data[pos : pos + rng.randrange(1, 40)]
    return bytes(data)


def main():
    exe, corpus = sys.argv[1], Path(sys.argv[2])
    rng = random.Random(20261221)
    n_checked = 0
    n_accepted = 0

    valid = sorted((corpus / "valid").glob("*.pkgrepo"))
    if not valid:
        raise SystemExit(f"no valid files in {corpus}")
    if not (corpus / "valid" / GRAMMAR_FILE).exists():
        raise SystemExit(
            f"{GRAMMAR_FILE} is missing, and with it most of the comparison of the grammar"
        )
    for path in valid:
        data = path.read_bytes()
        if not check(exe, data, path.name):
            raise SystemExit(f"{path.name}: rejected, but must be accepted")
        n_checked += 1
        n_accepted += 1

    # most invalid samples are variations of a template, which the reader's
    # test program knows how to write
    with tempfile.TemporaryDirectory(prefix="pk-test-pkgrepo-") as generated:
        subprocess.run([exe, "--write-invalid", generated], check=True)
        invalid = sorted((corpus / "invalid").glob("*.pkgrepo")) + sorted(
            Path(generated).glob("*.pkgrepo")
        )
        if len(invalid) < 100:
            raise SystemExit(f"only {len(invalid)} invalid samples, most of them are missing")
        for path in invalid:
            if check(exe, path.read_bytes(), path.name):
                raise SystemExit(f"{path.name}: accepted, but must be rejected")
            n_checked += 1

    for path in valid:
        orig = path.read_bytes()
        rounds = MUTATIONS_FOR_GRAMMAR_FILE if path.name == GRAMMAR_FILE else MUTATIONS_PER_FILE
        for _ in range(rounds):
            data = orig
            for _ in range(rng.randrange(1, 4)):
                data = mutate(rng, data)
            n_accepted += check(exe, data, f"mutation of {path.name}")
            n_checked += 1

    print(f"{n_checked} inputs compared, of which {n_accepted} were accepted")
    return 0


if __name__ == "__main__":
    sys.exit(main())
