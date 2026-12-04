# ndsrecomp Project Principles

Platform-specific specialization of the cross-project recomp
principles. The platform-agnostic rules (no stubs, fix-the-source,
no edit generated C, development rings, disasm-is-not-an-oracle) still
apply; this file adds the DS detail and, above all, the **dual-CPU**
detail that has no precedent in the other projects.

## Ground Truth

- The BIOS dumps and `firmware.bin` (each SHA-1-verified against a
  known-good hash) plus a trusted oracle are the behavioral source of
  truth. Primary oracle: **melonDS**. Secondary: **DeSmuME**.
- Generated C is evidence, not authority. If it is wrong, fix the
  recompiler / runtime / analyzer / config, then regenerate.
- GBATEK, no$gba notes, and public RE give symbols, boundaries,
  register layouts, and the firmware-header/boot format. They are
  reference, **not** an execution oracle. The emulator is.

## Player execution contract

Supported native services are the default. Keep one deliberate LLE reference
build; reference firmware/menu execution is its own title and does not gate
cartridge startup. BIOS services and direct boot must implement their real
caller-visible effects. Fabricated success and unimplemented service stubs
are never acceptable.

A declined HLE guard resumes ordinary guest dispatch. Where the original
body is generated, it runs recompiled; the HLE hook does not redirect it to
the interpreter. An uncovered guest body uses the counted CPU fallback
under the same coverage-miss contract as any other guest instruction.

Every player build must link the ARM9 and ARM7 interpreter floor. A missing
translated body executes the guest's bytes through that floor, is counted
and reported, and does not stop the game merely because translation is
missing. There is no player switch to disable fallback. Stop-on-miss belongs
only to a named QA build. Unmapped/invalid guest accesses retain their real
fault semantics; an instruction coverage miss is a different condition.

Report native and interpreted guest instructions separately for each CPU;
dispatch counts and native-service call counts are different units.

Keep original on-disk images read-only. Guarded writes to guest RAM and the
loaded cartridge image, runtime hooks and content overlays are supported mod
operations. Preserve identity, expected-byte checks, conflicts and rollback;
those checks must not become blanket bans on valid writes.

Development diagnostic rings are queried without an arming step. Player
builds keep rings and listeners off through the shared build policy.
Current-build snapshots may change format between versions; reject older
snapshots cleanly while preserving native battery/flash save data.

## HLE boundaries and reference evidence

The implementation contract is in `HLE_ARCHITECTURE.md`. Native services bind
to content/bank identity, not a bare address, and retain the observations the
caller actually consumes. Same-build peers must agree on simulation results.
Exact cycles, PCs, internal RAM bytes and matching reference traffic are not
universal HLE acceptance gates.

Reuse existing accepted evidence. Routine consolidation requires the scoped
build and one hidden, muted run through launcher Play, followed by owner
review. If Play cannot be driven without desktop automation, report that
limitation. Do not replace it with direct runner startup, comparison suites,
soaks or a new verification framework. Reference-debugging instructions are
for an explicitly requested investigation, not additional routine gates.

New optimization investigation and qualification require their own approved
scope. Moving an existing qualified mechanism into the shared engine is
consolidation; it does not authorize promoting an unqualified experiment.

## Dual-CPU semantics (DS-specific, no precedent in sibling projects)

Treat the ARM9 and ARM7 as **two cooperating CPUs**, not one.

- **Two cores, two ISAs.** ARM9 = ARMv5TE (BLX, CLZ, QADD/QSUB &
  saturated math, SMLAxy/SMULxy/SMLAWy, LDRD/STRD, PLD, MCR/MRC +
  CP15). ARM7 = ARMv4T (the GBA core). Decode and codegen must select
  the right ISA per CPU; do not assume v4T-only.
- **One scheduler, two timelines.** ARM9 runs ~2× the ARM7 clock.
  Interleave on a single event scheduler (mirroring melonDS), and
  resync at every cross-CPU boundary: IPC FIFO/SYNC, shared-WRAM
  access, and any I/O the other side observes. Coarse free-running of
  one CPU past a sync point is a correctness bug, not an optimization.
- **Never pause/step the two CPUs to "compare."** That is arm-then-
  capture in disguise (see DEBUG.md). Free-run, query the always-on
  rings, diff.
- **Shared memory is real.** Main RAM (`0x02000000`, 4 MB) is visible
  to both. Shared WRAM (`0x03000000`) has a runtime-configurable split
  via `WRAMCNT`. Model the split; don't pick "nearest convenient."
- **IPC is first class.** IPCSYNC (`0x04000180`) and IPC FIFO
  (`0x04000184`/`0x04100000`) carry the boot handshake. Their ordering
  and IRQ semantics must match hardware.

## Control-flow semantics (ARM/Thumb, both cores)

- **Interworking is first class.** BX / BLX / `LDR PC` / `LDM {pc}`
  switch ARM↔Thumb on bit 0 of the target. Block discovery follows
  both states. On ARMv5, `LDR/LDM` to PC also interworks (unlike v4T).
- **PC-visible pipeline.** ARM PC reads return `+8`, Thumb `+4`.
- **Condition codes & shifter carry-out** on every ARM data-processing
  op feed CPSR; model both.
- **Banked registers & modes.** SVC/IRQ/FIQ/ABT/UND banked R13/R14
  (+FIQ R8–R12), SPSR per mode, exception entry/return restore CPSR.
- **LDM/STM edge cases.** Empty list, base-in-list, `^` bit,
  write-back interactions — do not simplify.
- **CP15 (ARM9 only).** MCR/MRC p15 configure cache, the **MPU**
  (protection regions, not a full MMU), and **TCM** (ITCM/DTCM)
  base/size. TCM placement changes what addresses mean — model it.

## Runtime boundaries

- Bus primitives are faithful and boring. Region map: ARM7 BIOS, ARM9
  BIOS, main RAM, shared WRAM (split), ARM7 WRAM, ITCM/DTCM, I/O
  (per-CPU), palette, VRAM banks A–I (bank-mapped), OAM, GBA slot.
- Do **not** silence unmapped/unknown reads/writes. Every unknown I/O
  access emits a structured trace artifact. Magic returns are
  forbidden unless documented.
- Save-state restores both CPUs + memory + devices + a well-defined
  generated-code resume boundary.

## Hints are not correctness

Symbol/CFG hints bootstrap discovery; a function/table that *needs* a
hint exposes a discovery gap to fix in the analyzer so the next case
benefits. Per-target config is only for genuine facts (identity, entry
points, documented quirks), never to paper over a recompiler bug.

## Validation

A fix is done only when: (1) root cause explained; (2) the bug class
addressed/audited across sites; (3) generated C regenerated; (4) the
core builds and the runner builds; (5) a deterministic smoke / oracle
comparison exercises it. Smoke scripts and frame logs are
deterministic and rerunnable without manual reconstruction.
