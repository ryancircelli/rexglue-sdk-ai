#!/usr/bin/env python3
# SPDX-License-Identifier: 0BSD
"""Fail if a tree carries any line found only in the GPL BO2 port's own commits.

The line set lives outside this repository as SHA-256 hashes of normalised lines
(default ~/Games/Xbox360/bo2-build/provenance/hisonly.sha256, or $GPLCHECK_HASHES), so
neither the lines nor the hashes are published. Missing set = failure, never a pass.

  gplcheck.py [REV]            check every text blob at REV (default HEAD) in this repo
  gplcheck.py --make PKL [DIR..]  write the hash file from the audit's hisonly.pkl, minus every
                                 line found in the DIRs (the permissive sources his fork shares
                                 with ours: XeniOS 87b176a, Fable II Recomp for macOS 6f5459e,
                                 xenia-canary)
Lines in allowlist.txt (generic code, reviewed) never count.
Exit 0 = no hit, 1 = hits (listed as path:line), 2 = setup error.
"""
import hashlib, os, pathlib, re, subprocess, sys

DEFAULT = pathlib.Path.home() / "Games/Xbox360/bo2-build/provenance/hisonly.sha256"
HASHES = pathlib.Path(os.environ.get("GPLCHECK_HASHES", DEFAULT))
# Same file filter and normalisation as the audit (reports/metal360-public-readiness/gplcheck.py).
TXT = re.compile(r"\.(c|cc|cpp|h|hpp|mm|m|inc|cmake|txt|toml|py|sh|md|inja|json|metal|glsl|hlsl|route)$")


def norm(line):
    return re.sub(r"\s+", " ", line.strip())


def digest(line):
    return hashlib.sha256(line.encode()).hexdigest()[:24]


def candidate(line):
    return len(line) >= 25 and re.search(r"[A-Za-z]{3}", line)


def main(argv):
    if argv[:1] == ["--make"]:
        import pickle
        lines = pickle.load(open(argv[1], "rb"))
        for root in argv[2:]:
            for path in pathlib.Path(root).rglob("*"):
                if path.is_file() and TXT.search(path.name) and ".git" not in path.parts:
                    try:
                        lines -= {norm(l) for l in path.read_text("utf-8", "replace").splitlines()}
                    except OSError:
                        pass
        HASHES.parent.mkdir(parents=True, exist_ok=True)
        HASHES.write_text("".join(sorted(digest(l) + "\n" for l in lines)))
        print(f"wrote {len(lines)} hashes to {HASHES}")
        return 0
    if not HASHES.is_file():
        print(f"gplcheck: FAIL no line set at {HASHES} (set GPLCHECK_HASHES)", file=sys.stderr)
        return 2
    his = set(HASHES.read_text().split())
    allow = pathlib.Path(__file__).with_name("allowlist.txt").read_text().splitlines()
    his -= {digest(norm(l)) for l in allow if l.strip() and not l.startswith("#")}
    rev = argv[0] if argv else "HEAD"
    git = ["git", "-C", str(pathlib.Path(__file__).resolve().parents[2])]
    listing = subprocess.run(git + ["ls-tree", "-r", rev], capture_output=True, text=True, check=True).stdout
    blobs = [(l.split()[2], l.split("\t", 1)[1]) for l in listing.splitlines()
             if l.split()[1] == "blob" and TXT.search(l)]
    cat = subprocess.Popen(git + ["cat-file", "--batch"], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    hits = []
    for sha, path in blobs:
        cat.stdin.write((sha + "\n").encode())
        cat.stdin.flush()
        size = int(cat.stdout.readline().split()[2])
        data = cat.stdout.read(size)
        cat.stdout.read(1)
        if b"\0" in data[:8000]:
            continue
        for number, raw in enumerate(data.decode("utf-8", "replace").splitlines(), 1):
            line = norm(raw)
            if candidate(line) and digest(line) in his:
                hits.append(f"{path}:{number}: {line[:120]}")
    cat.stdin.close()
    cat.wait()
    for hit in hits:
        print(hit)
    print(f"gplcheck {rev}: {'FAIL' if hits else 'PASS'} {len(hits)} his-only lines in {len(blobs)} files")
    return 1 if hits else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
