Simply download the ZIP via the green "Code" button -> "Download ZIP" and unpack these files into your main CNF directory.

Supports every 21:9 and 32:9 resolution

# CNF ultrawide

Run `ultrawide-series-x.cmd` or `ultrawide-series-s.cmd` from the CNF folder to select the corresponding console profile. Both launchers read the game folder from `game-dir.txt` (written by CNF's `configure.cmd`), the base resolution from the game's settings (`data\7952987A\settings.ini`, set with F10), and the FPS cap, memory budget, and add-ons from `options.ini`. Use `-Intro` to play the intro video or `-Check` to verify that the required files are present without launching the game.

The Series S launcher selects the original Series S profile through CNF. Both profiles share the ultrawide display and input code. After a run, `logs\play.log` records the selected profile and the ultrawide output size.

The mod discovers the code and data it needs when CNF loads the game image. Updates that preserve those signatures can work with the same DLL, even if the addresses or file hashes change. If a signature cannot be resolved, the mod leaves the original display and input settings in effect and reports the reason in `logs\play.log`.

## Settings

`mods\ultrawide\settings.ini` is read at each launch. Its comments explain each key. `-Check` prints the values that will be used, and `logs\play.log` records the values the mod applied. If the mod rejects a value, the log names it and the default is used.

| Key | Default | Meaning |
| --- | --- | --- |
| `aspect_ratio` | `21:9` | `21:9` or `32:9`. The `-AspectRatio` launcher option overrides it. |
| `fov_scale` | `1.0` | Multiplies the camera's vertical FOV, which otherwise matches 16:9. Values below 1 bring the camera closer. The range is 0.3–2.0. |
| `hud_aspect` | `16:9` | The width of the gameplay HUD: `16:9`, `21:9`, `32:9`, any `W:H`, or a number such as `2.66667`. It is limited to the display width. |
| `hud_edge` | `0.25` | The fraction of the 16:9 interface width that moves to each side. The range is 0.05–0.45. |
| `hud_gap_fill` | `auto` | What fills the gaps between HUD strips: `auto` (only fullscreen overlays), `always`, or `never`. |
| `hud_seams` | `auto` | Where the strips meet: `auto` (at the clear column nearest `hud_edge` in each band of rows, decided on the GPU in the same frame), `delayed` (the same, decided on the CPU a few frames late), or `fixed` (at `hud_edge`). |

The game draws its whole interface into one 16:9 image. To widen the HUD, the mod draws that image as three strips. The left and right strips move out to the `hud_aspect` width, and the center strip stays in place. Elements in the corners, such as hints, the minimap, money, weapon, wanted level, and phone, move with the side strips. With `hud_gap_fill = auto`, the gaps between strips stay clear in gameplay, so an icon that crosses a strip boundary skips the gap. While a fullscreen overlay covers the interface, such as a screen fade or photo mode's dimming, the gaps are filled with the outermost columns of the interface stretched across them. A small shader (`overlay.hlsl`) checks the interface's four corners on the GPU each frame. Its result predicates the fill draws, which use CNF's own pipeline, so the fill matches the strips. `always` fills the gaps in every frame. Off-screen markers at the screen edge are then stretched into the gaps. `never` leaves the gaps clear. If the probe cannot be set up, `logs\play.log` says so and the gaps are filled only in photo mode. With `hud_seams = auto`, the spread HUD is built on the GPU in the frame it is shown (`remap.hlsl`):
1. A shader maps which parts of the interface hold anything, in 256 column blocks by 60 bands of rows.
2. A second shader chooses the boundaries in each band. A boundary that something crosses moves to the clear column nearest its `hud_edge` position, within 4–48% of the width from its side. Neighboring bands that the same element crosses, including up to two clear bands between lines of text, share one decision, so a panel or a paragraph moves whole with one strip. If no clear column exists in that range, the element is cut at `hud_edge`.
3. A third shader copies the interface into a wider image with the strips in place and the gaps filled as `hud_gap_fill` says. In `auto`, a row of a gap is filled only when it continues to both screen edges, as a fade does. CNF draws that image over the HUD's width with its own pipeline.

The descriptors come from CNF's own ring, and the image takes about 45 MB of video memory at 21:9 (more at 32:9 or for a 16-bit interface). Every 15 frames, the mod reads the map and the boundaries back and compares the GPU's choice with the same rule on the CPU. `logs\play.log` reports `GPU seams match place_seam` or the first band that differs. `delayed` is the earlier version of this: the CPU chooses from a copy that arrives 3–4 frames late, so a moving element can be cut for those frames. If `auto` cannot be set up, the log says so and `delayed` is used.

`fov_scale` changes the value that the camera's 16:9 aspect correction uses. That correction runs after the camera computes its FOV for each frame, so the factor does not accumulate. It applies to gameplay and to cutscene cameras that use the same path.

`build.cmd` rebuilds `bin\dxgi.dll` from the source with the Visual Studio C++ x64 tools. Close the game before running it.

## Display

The mod takes a base resolution and widens it to an ultrawide output at launch. Since larp `v2026.12.06-amd-4.5`, the base resolution is the game's own setting (F10, kept in `data\7952987A\settings.ini`). Older CNF packages kept it as `resolution` in `options.ini`, and that key still wins when it is there. Both launchers default to the `aspect_ratio` in `settings.ini` (21:9). Pass `-AspectRatio 32:9` for a 32:9 display. For example, `ultrawide-series-s.cmd -AspectRatio 32:9` with a base resolution of 2560×1440 selects 5120×1440.

| Base resolution | 21:9 output | 32:9 output | Centered interface |
| --- | --- | --- | --- |
| `default` or `2560x1440` | 3440×1440 | 5120×1440 | 2560×1440 |
| `1920x1080` | 2560×1080 | 3840×1080 | 1920×1080 |
| `3840x2160` | 5120×2160 | 7680×2160 | 3840×2160 |
| `1664x936` | 2240×936 | 3328×936 | 1664×936 |
| `1280x720` | 1720×720 | 2560×720 | 1280×720 |

When the selected output matches the Windows display resolution, the game fills the monitor in a borderless window. A smaller output, such as 21:9 on a 32:9 monitor, is shown pillarboxed: larp 4.5 fits the picture to the window, and the mod fits the interface to the picture. The standard launchers use the base resolution directly.

The 3D scene uses the ultrawide aspect ratio and the render scale selected in the game. The 16:9 interface layer, including the HUD and loading screen artwork, keeps its proportions in the center unless `hud_aspect` widens the HUD. Fullscreen menus, including the Map, Log, and Progress tabs, have black bars on both sides. Mouse clicks use the center area. Full-display recording captures the window overlay that draws the bars.

The mod hides its side bars while the game's `photomode` script is active. The photo capture pass uses the ultrawide output aspect when its code is recognized. The in-game aspect menu can still show the original framing presets.

The map uses the last mouse or controller input, including input before it opens. Moving the mouse, clicking, or scrolling makes the map cursor follow the pointer. Pressing a controller button or moving a stick or trigger switches the cursor back to the center.

With larp `v2026.12.06-amd-4.5`, the map mouse and the menu mouse positions are not ported yet. That release replaced larp's mouse handling with its own mouse and keyboard mode (Darner, `darner_mouse`), and the code the mod patched for the map cursor and the menu mouse is gone. The mod then leaves both to larp, and `logs\play.log` says so. The map cursor does not follow the mouse in either mode: with Darner mode on, the pointer moves on the map without effect, and with `darner_mouse = off` (in `options.ini` and in the game's F10 settings) the map ignores the mouse too. Display, HUD layout, loading screens, fullscreen menus and the controller work as described.

To move the mod, copy the `mods\ultrawide` folder (including `settings.ini`), `ultrawide-series-x.cmd`, `ultrawide-series-s.cmd`, and `bin\dxgi.dll` from this package. Both launchers use the original `bin\larp.exe`, the saves in `data\`, the cache in `cache\`, and the shaders and libraries in `bin\`. For a standard launch, use `series-x.cmd` or `series-s.cmd`.

The DLL source is in `ultrawide.cpp` and `layout.h` and is licensed under GPL-3.0-or-later. The in-memory game settings are based on [larp's 3440×1440 support](https://github.com/gamingwithhomie/larp/pull/182).


For any individual troubleshooting, contact me on Fluxer - Max200012#6609

<img width="3440" height="1440" alt="obraz" src="https://github.com/user-attachments/assets/25a898f0-8b6e-4246-8b13-d22a30a5374e" />

<img width="3440" height="1440" alt="obraz" src="https://github.com/user-attachments/assets/fb5e25fc-ee05-4640-8da9-0238f6446e2e" />

<img width="3440" height="1440" alt="obraz" src="https://github.com/user-attachments/assets/50a15d51-8dbb-4bc1-b277-352503b85874" />

<img width="3440" height="1440" alt="obraz" src="https://github.com/user-attachments/assets/27237f3b-84fc-42a9-8e55-dafbaa4e534d" />
