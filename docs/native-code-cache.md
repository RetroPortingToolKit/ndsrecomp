# Native code cache and frame costs

Both CPU translators watch the physical words fetched for translation. A word
snapshot is shared by every virtual alias of that storage. Inline CPU stores
check only the written range; page-only publications from the bus, generated
code, DMA and host services compare the fetched words on affected pages.
Unchanged code remains cached even when neighbouring data changes.

Changed words invalidate their ranges on every translated alias through the
native SDK. The SDK exits an executing block before applying that invalidation.
Mapping changes, CP15 changes and state restore retain full cache invalidation.
Capacity-driven SDK clears are counted separately. Published native stores
continue to protect translated physical pages and use the checked callback.

Every profile records per-field CPU/device stages, native compilation and
invalidation counts, CPU switches, sound mixing and 3D frame kicks. The clock
uses invariant TSC where available and steady clock elsewhere. Startup measures
the accounting-call cost; the report includes its estimated field-level cost.
Compile-bearing Run time includes the remainder of that Run after compilation;
it is not a pure compiler timer. Detailed SPU and 3D times are included in device
time, rather than additional stages.

`headroom` reads the summary over the private review interface. Add
`"records":true` for the field ring and retained stalls with neighbours.
`native_invalidations` reports causes and recent writer/page observations.
These queries do not arm recording. Diagnostics enabled in Mods saves the ring
at normal exit. Exit also prints the summary and native invalidation causes.

The `native_code_watch_test` target checks changed code in the actual native
SDK, CPU writes during execution, cross-CPU publication, virtual aliases,
same-value/data-only writes and bulk writes spanning physical pages.
