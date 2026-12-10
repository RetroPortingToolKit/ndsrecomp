# Standard developer review

The engine's `review` profile is optimized Release and enables the shared
diagnostics review target. Player `release` builds exclude it, their callback
source and the legacy listener. Enabling the standard target in a player profile
is a configuration error. Use the existing `tools/nds.py` source-build pipeline;
the review tool does not select a compiler or build policy.

The launcher and runtime inherit the panel's review environment. The runtime
publishes its own standard endpoint only after normal launcher Play and frontend
initialization. Polling and callbacks run at the existing joined between-frame
safe point, including while paused. Closing the panel leaves the runtime alive.
Explicit quit requests ordinary shutdown after the shared listener replies.

The optional launcher argument `--skip-launcher` starts the remembered game
through the same runner launch path, preserving saved settings, controls and
Mods. It requires an existing configured game image; otherwise it reports an
error and asks the caller to select one through the normal launcher first.
The default continues to show the launcher. This option does not enable review
capabilities in player builds.

Case `prepare` may name a `state` path. The native state loader retains its actual
build/ROM identity and network eligibility checks. An incompatible state reports
`failed` and stays paused; there is no compatibility migration or identity bypass.
The standard endpoint refuses the legacy measurement identity override. A case
without a state reports `cold_start`; Restart relaunches through normal Play.
Ready is reported after the prepared image has actually been presented.

Resume clears script capture input, held keys, touch and pending pointer actions
before returning live control. Normal recording/mod choices remain independent.
Pause remains a runtime control, never a launcher/settings action.

Default PNG capture observes the complete presented client content. A single
stacked or picture-in-picture window retains its actual selected layout. For
separate windows, the full top and bottom client images are joined vertically
without rescaling. Optional `top` and `bottom` views are advertised only for that
separate layout. SDL readback happens before swap; GL reads the actual swapped
window. Capture may redraw the joined current scene but never advances the guest
or captures the desktop. PNG encoding and all protocol/JSON handling remain in
the pinned shared diagnostics component.
