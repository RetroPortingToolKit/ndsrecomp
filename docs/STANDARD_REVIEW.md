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

## Automatic startup through normal Play

Use the shared launcher's existing `LNG_SCRIPT=wait-ready;play` interface for
the panel's Skip Launcher option. It waits for launcher preparation, then calls
the normal Play handler with its image/BIOS validation and saved settings,
controls and Mods. No DS-specific bypass flag or alternate launch path is needed.

Copy [review-panel.example.json](review-panel.example.json) beside an optimized
developer package's `nds-recomp.exe`, naming it `review.json`. The package must
already contain its compiled runtime and normal dependencies. From the QA panel
checkout, open it with a separate review work folder, for example:

```powershell
py -3 -m recomp_qa_panel --manifest E:\qa-review\nds\review.json --work-root E:\qa-work\nds
```

With Skip Launcher off, use normal launcher startup to select the retail image
and configure the isolated review profile. For a later opening, turn Skip
Launcher on. The manifest uses the same command for both paths and adds
`LNG_SCRIPT` only to automatic startup:

```json
{
  "launch": ["./nds-recomp.exe"],
  "launch_direct": ["./nds-recomp.exe"],
  "launch_direct_env": {"LNG_SCRIPT": "wait-ready;play"}
}
```

This requires a QA panel version supporting `launch_direct_env`. The global
choice is captured when the session opens and retained on Restart. Launcher-only
cases still use the launcher. The application continues to apply its normal
validation; automatic startup does not waive it or enable a review listener in
a player build. On Linux, adapt the executable name and paths to the developer
package. Keep review results and profiles outside source commits.
Replace the example case with the actual fix or feature being reviewed, adding
a current-build prepared state when needed.

## Runtime review behavior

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
