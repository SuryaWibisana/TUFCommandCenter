# TUFCommandCenter

Fan control for the ASUS TUF Gaming A15 (2022), FA507R series, on Windows 10 and 11. One file, no installer, no administrator rights. It goes online only to look for updates on GitHub.

## Use
1. Close or uninstall Armoury Crate and G-Helper first. Two fan apps will overwrite each other. Keep the **ASUS System Control Interface** driver, because TUFCommandCenter talks to the laptop through it.
2. Run `TUFCommandCenter.exe`. It changes nothing until you pick a mode.
3. Pick **Silent**, **Balanced** or **Turbo**. These are ASUS's own modes, so they change power limits as well as fans.
4. Turn on **Use my own curve** and drag the points. Each mode keeps its own CPU and GPU curve.

Closing the window keeps TUFCommandCenter in the tray, where the number is the CPU temperature. Quit from the tray menu to hand the fans back to ASUS.

Keyboard: Tab moves between controls. On the graph, Left/Right picks a point, Up/Down changes its speed, Shift+Left/Right changes its temperature.

**Full speed** works in any mode. The fans can take over a minute to reach it (around 6200 rpm CPU, 6800 rpm GPU). When Windows puts the NVIDIA GPU to sleep, the laptop itself stops the GPU fan, even at full speed.

## Coming from FanDeck
Version 1.0 was called FanDeck. Quit it from its tray menu and delete `FanDeck.exe`. Your settings carry over.

## Readings
- GPU temperature comes from the NVIDIA driver, and only while the window is open, so TUFCommandCenter does not keep the GPU awake. "Asleep" means Windows has powered the GPU down.
- "ASUS curve (estimate)" means the laptop did not report its own curve. The graph then shows typical values, while the laptop still runs ASUS's real one.

## Safety
- The laptop's firmware runs the curve, so it keeps following temperature even if TUFCommandCenter closes or crashes.
- Points cannot go into the red area, and speed can never drop as temperature rises.
- If the laptop refuses a curve, TUFCommandCenter puts ASUS's mode back.
- On any model other than FA507R, the controls stay off.

## Updates
TUFCommandCenter checks GitHub Releases after starting and every 12 hours. Click **Update to x.y.z** at the bottom of the window to install.
To publish one, raise both numbers in `src/version.h` and push to `main`.

## Build
`./build.sh` with MinGW-w64. `TUFCommandCenter.exe --demo` runs against a simulated laptop.

Settings are in `%APPDATA%\TUFCommandCenter\settings.ini`. The firmware codes are the ones used by the Linux `asus-wmi` driver and the G-Helper project; no code from either is included.
