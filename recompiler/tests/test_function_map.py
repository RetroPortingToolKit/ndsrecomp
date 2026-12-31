"""nds_recompile --discover and --emit-functions on a small title, and the scoring of its map.

A main program with a startup copy, and an overlay with an initializer table.
"""

import argparse
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

MAIN = [
    0xe59f0018,  # 02000000: ldr r0, [pc, #24]   copy source
    0xe59f1018,  # 02000004: ldr r1, [pc, #24]   copy target
    0xe3a02040,  # 02000008: mov r2, #64
    0xe4903004,  # 0200000c: ldr r3, [r0], #4
    0xe4813004,  # 02000010: str r3, [r1], #4
    0xe2522004,  # 02000014: subs r2, r2, #4
    0x1afffffb,  # 02000018: bne 0200000c
    0xe59ff004,  # 0200001c: ldr pc, [pc, #4]
    0x0200002c,  # 02000020
    0x01ff8000,  # 02000024
    0x01ff8000,  # 02000028
]
COPY = [0xe92d4010, 0xe3a00001, 0xe8bd8010] + [0x9e3779b1 * k & 0xffffffff for k in range(1, 14)]
OVERLAY = [
    0xe92d4010,  # 02010000: push {r4, lr}
    0xfa000000,  # 02010004: blx 0201000c
    0xe8bd8010,  # 02010008: pop {r4, pc}
    0x4770200a,  # 0201000c: movs r0, #10; bx lr
    0x02010000,  # 02010010: initializer table
    0x00000000,
]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--recompiler", type=Path, required=True)
    parser.add_argument("--score", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.work) as temporary:
        root = Path(temporary)

        def program(name, base, words, extra=""):
            image = struct.pack(f"<{len(words)}I", *words)
            (root / f"{name}.bin").write_bytes(image)
            (root / f"{name}.toml").write_text(
                f'[program]\nname="{name}"\nid="{name}"\ncpu="arm9"\nisa="armv5te"\n'
                f'load_address={base:#x}\nentry_pc={base:#x}\nsize={len(image)}\n'
                f'[identity]\nsha1="{hashlib.sha1(image).hexdigest()}"\n{extra}')
            return ["--program", str(root / f"{name}.toml"), str(root / f"{name}.bin")]

        found = root / "map.json"
        command = [str(args.recompiler.resolve()), "--discover", str(found)]
        command += program("main", 0x02000000, MAIN + COPY)
        command += program("overlay", 0x02010000, OVERLAY,
                           "[overlay]\nid=0\nbss_size=0\nstatic_init_start=0x02010010\nstatic_init_end=0x02010018\n")
        result = subprocess.run(command, capture_output=True, text=True, timeout=60)
        assert result.returncode == 0, result.stderr
        programs = {p["name"]: p for p in json.loads(found.read_text())["programs"]}
        starts = {n: [f["start"] for f in p["functions"]] for n, p in programs.items()}
        assert starts == {"main": ["02000000"], "main@01FF8000": ["01FF8000"],
                          "overlay": ["02010000", "0201000D"]}, starts

        # Given twice, a program is one, with the entries of both; so is a bank that is a startup copy.
        twice = [*command[:2], str(root / "twice.json"), *command[3:]]
        twice += program("copy", 0x01ff8000, COPY)
        program("overlay_bank", 0x02010000, OVERLAY)        # its configuration does not say that it is one
        (root / "list.txt").write_text("overlay_bank.toml\noverlay_bank.bin\n")
        twice += ["--programs", str(root / "list.txt")]
        result = subprocess.run(twice, capture_output=True, text=True, timeout=60)
        assert result.returncode == 0, result.stderr
        assert (root / "twice.json").read_text() == found.read_text(), result.stdout
        (root / "list.txt").write_text("overlay_bank.toml\n")
        assert subprocess.run(twice, capture_output=True, timeout=60).returncode != 0, "half a program is accepted"

        emitted = root / "functions"
        again = [command[0], "--emit-functions", str(emitted), *command[3:]]
        result = subprocess.run(again, capture_output=True, text=True, timeout=60)
        assert result.returncode == 0, result.stderr
        about = {p["name"]: p for p in json.loads((emitted / "fn.json").read_text())["programs"]}
        assert {n: p["functions"] for n, p in about.items()} == {n: len(s) for n, s in starts.items()}, about
        text = (emitted / "fn_000.c").read_text()
        assert "fn_main_02000000(" in text and (emitted / "fn_table.c").exists()

        entries = {n: sum(p["entries"].values()) for n, p in about.items()}
        result = subprocess.run([*again, "--longest-path", "1"], capture_output=True, text=True, timeout=60)
        assert result.returncode == 0, result.stderr
        about = {p["name"]: p for p in json.loads((emitted / "fn.json").read_text())["programs"]}
        assert max(p["longest_path"] for p in about.values()) <= 2, about    # the halves of a Thumb BL stay together
        assert sum(sum(p["entries"].values()) for p in about.values()) > sum(entries.values()), (entries, about)

        def score(blocks, *extra):
            census = root / "census.json"
            census.write_text(json.dumps({"blocks": {"main": ["200000C", "1FF8004"], "overlay": blocks}}))
            out = root / "score.json"
            done = subprocess.run([sys.executable, "-I", str(args.score), str(found), str(census), "--out", str(out),
                                   "--blocks", "main@01FF8000=main", *extra], capture_output=True, text=True, timeout=60)
            return done.returncode, {p["name"]: p for p in json.loads(out.read_text())["programs"]}

        code, good = score(["2010000", "201000F"], "--minimum", "100", "--no-conflicts")
        assert code == 0 and good["overlay"]["recall"] == 100 and good["main@01FF8000"]["census"] == 1, good
        code, bad = score(["2010000", "2010002", "201000C", "2010014"], "--minimum", "99.5")
        assert code != 0 and bad["overlay"]["recall"] == 25
        assert bad["overlay"]["kinds"] == {"inside an instruction": 1, "wrong instruction set": 1, "no function": 1}, bad

        (root / "main.bin").write_bytes(b"\0" * 8)
        assert subprocess.run(command, capture_output=True, timeout=60).returncode != 0, "a wrong image is accepted"


if __name__ == "__main__":
    main()
