# Pinned native CPU SDK

The Windows/x64 and Linux/x64 native ARM implementation uses the engine submodule
`external/dynarmic`, from `RetroPortingToolKit/nds-dynarmic` default-branch
commit `edc803ba852cbeb3e935335bae48b4a7865b576e`.

Initialize it with the other engine dependencies:

```sh
git submodule update --init --recursive
```

The source contains the existing read-only page table, cold register allocation,
prepared-block and observation-callback integrations. It matches the previously
qualified upstream `a41c380246d3d9f9874f0f792d234dc0cc17c180` plus those four
patches. See the dependency's `UPSTREAM.md` for provenance and retained notices.
The engine does not apply patches to a dependency's working tree.

The shared build selects this pin automatically. `NDS_ARM9_DYNARMIC_ROOT` is an
explicit development source override; build its library and consumer together
so headers and callback ABI agree. The portable recompiled/interpreted CPU path
remains available on hosts without a qualified x64 implementation.
Current CMake versions may require `CMAKE_POLICY_VERSION_MINIMUM=3.5` for the
SDK's bundled dependencies.

`runner/cmake/dynarmic-published-stores.patch` is retained as the historical
source proposal for the separately documented published-store experiment. It
is not applied, included in the pinned SDK, or enabled in normal builds.
`NDS_NATIVE_PUBLISHED_STORES=ON` still requires a source dependency that already
implements that interface; it does not cause the build to patch any files.