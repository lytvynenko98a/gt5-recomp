# A-Spec Night Run — WPF prototype

This folder is the start of the new UI layer. It is deliberately separate from the WinForms
launcher so the working launcher is not broken while the pages are migrated.

Build (Windows' own .NET Framework WPF compiler, nothing to install):

```powershell
powershell -ExecutionPolicy Bypass -File night-ui\build-night.ps1
```

This writes `GT5Night.exe` in the repository root. Run it by double-clicking, or:

```powershell
.\GT5Night.exe
```

## What is real in this first prototype

- The window is chromeless WPF and the 1440 × 900 approved mockup scales uniformly when resized.
- **START** is rebuilt as the approved Play sheet: metallic `GRAN TURISMO 5`, red `5`, circuit
  outline with the SVG's start grid and numbered sector markers, diagonal sweeps, six-cell
  `CURRENT SETUP`, footer actions. Display uses the mockup's smaller, rotated, radially masked route.
- The header uses the game's own Gran Turismo logo (`GT5/vfs/PS3_GAME/ICON0.PNG`) when the installed
  build has it; a source-only copy without the icon falls back to the painted GT5 monogram.
- The night scene follows the mockup: red and blue ambient halos, 4 px carbon weave, grain, vignette,
  outlined giant `5` (660 px on Play, 530 px on Display), exact red gradients and key glows.
- Letter tracking from the CSS is reproduced (hair-space advances calibrated to the bundled faces);
  Play spec values use rich small units (`DirectX 12`, `60 fps`).
- **DISPLAY** is rebuilt as the two-column setup sheet with four clipped panels and custom field
  controls (not native Windows combo boxes), including the focused Resolution row, fade-out
  accents, fold lines and blue B-Spec rows.
- Clicking a field opens a real dark dropdown list (not click-to-cycle): selected row marked, mouse
  hover, Up/Down, Enter/Space and Escape work, clicking outside closes it. Reset Page reloads values.
- **Display is wired to the real `GT5\settings.bat`.** The 12 fields on this sheet (frame rate,
  frame generation, vsync, resolution, window, shape, anti-aliasing, shader loading, shadows,
  shadow reach, reflections) read the current values and save changes immediately through the
  upstream `Gt5Launcher.Settings` code (reflection adapter to the still-present WinForms exe).
  The Play cards for Resolution, Window and Frame rate follow the saved values.
- **PLAY starts the game** through `GT5\play.bat` when `GT5\build\gt5.exe`, the ELF and the volume
  are present. Missing files show a clear footer message (the source clone has no built game).
- The 13 header swatches (A-Spec Red + the 12 GT Mode My Home Theme Color colours sampled from
  the user's game screenshot) recolour all accent surfaces live and persist through
  `GT5_LAUNCHER_ACCENT` in `GT5\settings.bat`. Light accents switch text to dark ink.
- Custom title bar buttons, drag-to-move, maximize, Esc to close.

## Still a prototype, not yet a replacement

- **Only the 12 fields on the new Display sheet are wired.** The full upstream Display/Colours page
  has more rows; those and the add-on installer for DLSS/FSR are not in WPF yet.
- The launch bridge is deliberately small: it starts `play.bat`; the upstream running indicator,
  window placement, log watching, shader preparation and update checks still live in WinForms.
- DETAIL, CONTROLS, GAME, MODS, LAN PLAY, UPDATES and HELP currently show a footer status message
  instead of switching pages. Search is visual only.
- Russo One, Exo 2 and IBM Plex Mono TTFs from the HTML mockup are bundled in `night-ui/fonts/`
  (SIL OFL; licences alongside them). WPF loads them from there; installed Arial Black /
  Bahnschrift / Segoe UI / Consolas remain the fallback if the folder is removed.

## Migration order

1. Settings adapter for Display + real Play launch through `GT5\play.bat`.
2. DETAIL, CONTROLS, GAME (same generated rows, custom WPF fields).
3. BASICS / simple view and search.
4. MODS, LAN, UPDATES, HELP, their dialogs and background tasks.
5. Cutover: make the WPF executable the launcher built by `build-launcher.ps1`; keep the old
   WinForms exe only as a fallback until every page is at parity.

Screenshots for review are in `ui-review/wpf-prototype/`.

Public screenshots in `night-ui/screenshots/` use only the fan-made fallback monogram (no game
artwork): `public-play.png` and `public-display.png`.

Headless renders for comparison and regression checks:

```powershell
.\GT5Night.exe --render out.png play red
.\GT5Night.exe --render out.png display myhome-ocean
```
