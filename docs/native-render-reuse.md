# Reusing completed native 3D images

The native OpenGL path reuses the completed image when a field has no new
geometry, drawing-register change, texture change or palette change. It also
requires the same renderer output width, scale and polygon setting. Reset,
state restore and renderer reconstruction invalidate reuse. Clear-bitmap
software rendering continues to produce its own image.

Reuse skips the complete duplicate draw, packing, capture snapshot and readback
submission. The previous immutable capture reference remains available. Flat
texture coherence may consume dirty markers while checking reuse, so uploads
also compare the content versions used by the completed draw.

The headroom record counts `new_3d_pictures` separately from guest fields.
CPU phase times use one in sixteen rounds and are labelled estimates; total
emulation, presentation, SPU and 3D-kick times remain measured each field.
`sampled_executor_ns` and `executor_samples` measure one in sixty-four native
executor calls, excluding calls that compile code. Their ratio separates
execution and callbacks from the scheduler's register/slice bookkeeping.
