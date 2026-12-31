# Function-native ARM9

What runs the ARM9 by default, in every title: one C function for each guest function,
called as a host function, with the interpreter of the shared core for whatever has no
function or was changed. The ARM7 stays on the JIT. The two executors from before, the
JIT and the static banks, are still there.

Build: `tools/nds.py build` makes the function code of every cartridge title. The
recompiler finds the functions of the ARM9 main program, its startup copies (ITCM), all
overlays and FreeBIOS together and writes `BUILD/functions/fn9*.c` (generated from the
cartridge: never commit or distribute the sources). They come from the cartridge itself:
an overlay has function code whether or not the title lists it as a bank. When it cannot,
the build warns, goes on without, and `build-identity.json` says why.

## Staying on the executor from before

| Who | How | Effect |
|---|---|---|
| Title | `[execution]` `arm9 = "jit"` in its `game.toml` | Its default is what it was: the JIT, or the static banks where there is no JIT. The function code is still built and can be chosen by hand. |
| Build | `tools/nds.py build --function-native off` | The function code is left out. `on` makes a build fail that cannot have it; `auto` is the default. |
| Run | `nds_runner --cpu-executor arm9=jit`, or `arm9=static` | This run. `arm9=function-native` chooses the functions, also against the title's setting. |
| Run | `--execution-model faithful` | The reference profile as always, both CPUs on the static banks. |

The launcher starts the runner with `--execution-model default`. Neither it nor the
settings file has an execution choice for players. The executor is part of the savestate
and netplay identity; the identities of the other executors have not changed.

## Falling back

Where the functions cannot run, the ARM9 has its executor from before. The game starts
all the same, and no mod is refused. The reasons are counted: in the start line
`[execution] executors:`, the exit line `[function-native] not used:` and the debug command
`execution_model`:

| Reason | When |
|---|---|
| `not_built` | the function code was left out |
| `no_function_map` | the build found no usable functions in the image |
| `host_cpu` | this host does not run the performance profile |
| `platform_extension` | an extension replaces the round of the scheduler |
| `offline_arm7` | the offline ARM7 services were asked for (`NDS_OFFLINE_ARM7=1`), which do so too |
| `other_image` | the cartridge is not the one the functions were made from |
| `firmware_start` | the console's firmware runs first and has no functions |
| `debugging` | an instruction hook, deep trace, breakpoint or forced interpreter is armed at the start |

`--cpu-executor arm9=function-native` is a request and not a default: it is refused for
the first two and for those that replace the round. Something armed later does not change
the executor; the interpreter runs every instruction while it is, counted as `observed`.

## From round to round

While the guest runs, a round of the scheduler is 64 system cycles or shorter: too short to
leave all host functions at its end. So the guest's calls stay on the host stack while
other rounds run.

- A body counts fuel down, two cycles for each instruction. It looks at it at its
  safepoints (where it starts, at loops, after calls), which are at most 32 instructions
  apart. It asks `fn_attention` when the fuel is used up there, and at once after an
  access or another instruction that the engine did for it, if that has set
  `g_nds_fast_limit` to 0: a device, an interrupt, a write to code.
- `fn_attention` deals with what is due, in this order, and starts again after each
  action: a stored C++ exception or a debug stop; HALT, a DMA that stops the ARM9, or the
  end of the machine; page tables and code that changed; the end of the slice; an interrupt
  that is not masked.
- At the end of a slice `scheduler_service_arm9` finishes the round from inside (devices,
  the ARM7) and begins the next one, until the ARM9 runs again. The body goes on where
  it was.
- An interrupt or SWI runs in a runner of its own on top. It is over when the guest is
  back at the address, stack pointer and processor mode from before.
- Host frames are dropped when a handler returns to another thread, when a function that
  waits was changed, when calls nest too deep, at the end of the run (a frame, for the
  player), and for an ARM9 that stops for good, a debug stop or an exception. All of the
  guest's state is in `g_cpu` then, so nothing is lost: the ARM9 goes on from there.

## Parts

| Piece | Where |
|---|---|
| Emitter, runner, interpreter steps, code identity | `external/arm-recomp-core/function/` |
| Clock, devices, interrupts, notices about code, counters | `runner/src/function_provider.*` |
| Staying on the host stack from round to round | `scheduler_service_arm9` in `runner/src/scheduler.cpp` |
| What an instruction costs, for both sides | `recompiler/support/function_cost.h` |
| What an inline store owes the engine | `runner/src/function_consumer.h`, `guest_pages.*` |

Mods: a write to guest RAM or to the loaded image that changes a function sends it to
the interpreter at its next instruction; writing the old bytes back makes it native
again. `nds_function_native_hook` calls host code when a function starts.

Native services of a title (`native_service_entries.h`) stand for the same guest code as
with the JIT, at each of their entries and continuations. The proof of the dispatcher is
used; where it fails, the guest's code runs. `native_service_calls` counts them.
`nds_function_native_place` does the same for other host code.

Development settings, fixed at the first run: `NDS_FUNCTION_NATIVE_BODIES=0` interprets
everything; `NDS_FUNCTION_NATIVE_LEAVE=round` drops all host frames after each slice.
Neither may change anything the guest can see. The debug command `function_native`
(`"events":true` for the last leaves, misses and changes) and the exit report give the
counters.

Overlays that share an address are told apart by their bytes: a function is bound when
it is entered and equal, and a load over a bound page drops waiting frames of changed
functions (`overlays` in `function_provider_test`).

`sched_state` has what ended the rounds, for every executor: `rounds_run` (the ARM9 ran)
and `rounds_waited`, by 64-cycle limit, device deadline, idle timer, a deadline that came
nearer (`shortened`), and an ARM9 stopped by HALT or DMA.
