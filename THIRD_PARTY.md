# Third-party code, assets, and credits

The original project files are offered under the MIT license in `LICENSE`. Third-party components retain their own terms. This repository does **not** include inFAMOUS 2 game data, Sony firmware, PRX/SPRX files, disc images, signing certificates, or private keys.

## Pinned upstream sources

- **inFAMOUS 2 Recomp** — <https://github.com/bhuiyah/infamous2-recomp>, commit `6d41ba80c178f61900cf353649824ab54cbc084c`; MIT. The requested desktop source/configuration files are imported at that pin. `docs/images/` and desktop launcher scripts were excluded from this import.
- **ps3recomp** — <https://github.com/sp00nznet/ps3recomp>, commit `a679051ef304555291de2eb3ec8a3dbf64a761a8`; MIT, copyright Ned Heller / sp00nznet and contributors. The source is vendored in `ps3recomp/`; `ps3recomp.pin` records the exact commit. `patches/ps3recomp/0001-entry-envp-and-lwcond-layout.patch` is applied under the same MIT terms. The firmware-derived `fw_spu/` tree was removed. The Round 1 UWP target does not link this runtime.
- **DemonSoulsXbox** — <https://github.com/youdedend/DemonSoulsXbox>, commit `da113f038ccfae2c45732ad7def6f9abf77986a7`. Only AppContainer-safe shell/renderer mechanics and the separately licensed font/icon assets were reused for this adaptation. No Demon’s Souls artwork, identity, save/backup actions, guide content, signing material, or game-specific data is included. Upstream terms remain with their respective authors; this notice does not relicense that code.
- **Xbox UWP playbook** — <https://github.com/youdedend/xbox-uwp-playbook>, commit `9f7ecff7ec13db15fe1e291d3ebbc28a88de6088`. Hardware-detection and AppContainer mechanics were consulted/adapted. Its desktop-oriented examples were not copied as runtime dependencies.

## Fonts and controller icons

The files under `xbox/Assets/fonts/` and `xbox/Assets/icons/` were copied without modification from the pinned DemonSoulsXbox asset bundle:

- Cinzel and Source Sans 3 — SIL Open Font License 1.1; see `xbox/Assets/licenses/Cinzel-OFL.txt` and `SourceSans3-OFL.txt`.
- Amiri — SIL Open Font License 1.1; see `xbox/Assets/licenses/Amiri-OFL.txt`.
- Noto Sans Arabic — SIL Open Font License 1.1; see `xbox/Assets/licenses/NotoSansArabic-OFL.txt`.
- Kenney Input Prompts 1.5A Xbox Series controller icons — CC0 1.0; see `xbox/Assets/licenses/Kenney-CC0.txt`.

The exact bytes and SHA-256 hashes are recorded in `xbox/Assets/ASSET_PROVENANCE.md`.

## Original Xbox UI artwork

`StoreLogo.png`, `TileLogo.png`, `SmallLogo.png`, `WideLogo.png`, `LargeTileLogo.png`, `SplashScreen.png`, their scale-200 variants, and `ui/backdrop*.jpg` are original deterministic output of `xbox/Assets/generate_assets.py`. They use mathematical gradients and geometric shapes only; no game, console, Sony, Sucker Punch, FromSoftware, or Demon’s Souls pixels are used. The generator and original artwork are dedicated to CC0 1.0; see `xbox/Assets/licenses/IF2-Original-CC0.txt`.

## Desktop/runtime references

The desktop target may still use the imported inFAMOUS 2 and ps3recomp sources. Optional developer tools such as RPCS3, Ghidra, LLVM, and third-party upscalers are not bundled and retain their own licenses. See the upstream projects and their documentation for those terms.

## Acknowledgements

Thanks to the inFAMOUS 2 Recomp, ps3recomp, DemonSoulsXbox, and Xbox UWP playbook contributors, the font authors, Kenney, and Sucker Punch Productions for the original game.
