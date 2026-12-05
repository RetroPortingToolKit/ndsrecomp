# Optimized builds

Use the shared `tools/nds.py` command for every title. `review` and `release`
enable engine LTO and profile-guided optimization by default. Generated banks
keep their normal optimization and remain opaque to engine LTO.

The first optimized build compiles an instrumented engine, stages it privately,
and uses the normal launcher's Play action for 900 hidden, muted guest fields.
It then rebuilds the engine with those profiles. This is compiler training of
normal cartridge boot, not gameplay acceptance. Unvisited code keeps normal
optimization. The training save/settings are isolated under the build tree.
There is no wall-clock termination limit.

Unchanged source, pinned dependencies, compiler, title and profile reuse their
training. Compatible generated banks and SDK objects are not rebuilt between
training and use. Engine compiler caching is bypassed only for objects that
consume or generate profiles. Counter files, training logs and receipts live
under the selected non-system build directory.

`--pgo generate` and `--pgo use` expose the two phases for a custom workload;
both must use the same build directory and profile. `--pgo off` and `--ipo off`
support a deliberate development comparison. The release packager requires
trained PGO, LTO, disabled development rings/listeners and the source pins on
their default branches. The private `review` profile cannot be packaged.

Startup prints the actual profile, optimization, LTO, PGO and ring selections.
Build identity also records the LTO/PGO selections. Profile files are generated
build inputs, not source artifacts.
