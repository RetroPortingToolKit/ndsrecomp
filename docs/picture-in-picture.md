# Nintendo DS picture in picture

The launcher's Display layout choices include picture in picture in each of
the four corners. Existing Stacked window and Separate windows choices keep
their saved indices and defaults. The first PiP choice places the bottom
screen at the bottom right, with the top screen as the main view.

The runner also accepts `--screen-layout pip`, `--pip-corner bottom-right`
and `--pip-main-screen top`. The corresponding `[display]` configuration
keys are `screen_layout`, `pip_corner` and `pip_main_screen`. All four
hyphenated corner names are supported. Generic hosts may make the bottom
screen the main view; Mario Kart DS and Metroid Prime Hunters disable that
capability in their launchers and reject that request in the runner.

`display.pip_inset` in the title's configuration chooses the inset. `overlay`,
the default, keeps it inside the visible main content and shows the whole LCD,
so a title that widens both screens gets a wide inset. `beside` always shows the
console's own 4:3 LCD and puts it in the free space beside the main view as far
as the window has any; the main view gives way to the other side when needed.

Both LCDs preserve their aspect at every window size. Touch input maps to the
native lower-screen area, excluding adaptive margins and an occluding upper
inset. A captured FPS mouse retains its capture behavior. The virtual stylus
uses the same lower-screen rectangle.

The native display service draws both LCDs through its existing GPU shader
in one GL window. SDL/reference presentation uses the same layout rectangles.
The layout changes only host presentation; guest engine-to-LCD routing and
native save data remain unchanged.
