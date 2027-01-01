# inFAMOUS 2 Recomp for Xbox Series X|S

**Round 1 — AppContainer UI and hardware dry-run.** This branch builds a self-contained Xbox Series X|S Dev Mode UWP shell for inFAMOUS 2 Recomp. It is independent of the desktop runtime and **does not link or execute the PS3 guest runtime**. Round 2 will separately adapt that runtime.

> **No copyrighted game files, firmware, PRX files, disc images, signing certificates, or private keys are included.** Supply your own legal copy of *inFAMOUS 2* when Round 2 needs game input.

## What Round 1 contains

- A native `windowsApp` UWP package manifest with a new IF2 identity and original obsidian/electric-cyan artwork.
- A C++/WinRT `CoreApplication` shell, Xbox controller and keyboard input, PLM handling, and a UI-only D3D12/Direct2D/DirectWrite renderer.
- Bounded AppContainer-safe scanning of USB, DevelopmentFiles, and LocalState locations. It recognizes `BCUS98125`, `BCES01143`, and `BCES01144` through `PARAM.SFO`, plus ELF/SELF signatures and ISO candidates.
- Ten persistent `if2.ini` preferences, English/Arabic UI strings, a five-chapter setup guide, and `if2_boot.log` diagnostics.
- A deliberately small `dryrun_guest.cpp` stub. A successful result means **the shell dry-run passed**, not that a game ran. The UI says this explicitly.
- Original procedural package artwork and its generator, bundled font/icon licenses, and exact SHA-256 provenance in `xbox/Assets/ASSET_PROVENANCE.md`.

The desktop game target and Round 2 runtime are not part of the UWP dry-run target. DemonSoulsXbox was used only for AppContainer-safe mechanics and permissively licensed font/icon assets, not for its game-specific content.

## Build the Round 1 UWP dry-run

Requirements: Windows 10/11 with the Windows 10 SDK, Visual Studio 2022 MSVC x64 tools, CMake 3.20+, Ninja, Python 3, and `makeappx.exe` from the Windows SDK. The build must use the MSVC **Store CRT** (`lib/x64/store`), not the desktop CRT.

From a Visual Studio x64 Developer Command Prompt:

```bat
cmake -S . -B build-uwp -G Ninja ^
  -DIF2_UWP_DRYRUN=ON ^
  -DCMAKE_SYSTEM_NAME=WindowsStore ^
  -DCMAKE_SYSTEM_VERSION=10.0.19041.0 ^
  -DIF2_VC_STORE_LIBDIR="C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\MSVC\<version>\lib\x64\store" ^
  -DCPPWINRT_ROOT="C:\path\to\unpacked\Microsoft.Windows.CppWinRT"
cmake --build build-uwp --config Release
```

`CPPWINRT_ROOT` must contain `build/native/cppwinrt.exe`. CI locates an SDK-provided generator or fetches the pinned `Microsoft.Windows.CppWinRT` package. The target does not compile or link `generated/ppu`, `src/`, `ps3recomp_runtime`, `cellAudio.c`, or `cellPad.c`; it uses only host-side input headers/adapters and a no-op audio lifecycle stub for the dry-run.

Discover the Store CRT and its three App runtime DLLs (`vcruntime140_app.dll`, `vcruntime140_1_app.dll`, and `msvcp140_app.dll`), then package without signing:

```bat
pwsh -NoProfile -File scripts/xbox_package.ps1 ^
  -BuildDir build-uwp -OutputDir build-uwp/package ^
  -RuntimeDllDir "C:\path\to\store-runtime-dlls"
```

The unsigned `build-uwp/package/InFamous2Recomp.appx` is for your own Dev Mode signing/deployment process. **It is not signed by this repository and has not been installed on Xbox hardware in this workspace.** Sign it with your own certificate whose subject matches `CN=InFamous2Xbox`, or update the manifest publisher and signing identity together.

The packaged executable defaults to `IF2_UWP_DRYRUN=1`. Setting it explicitly to `0` makes the dry-run refuse to run. Launch requires a supported SFO/ELF/ISO candidate; the stub never loads a game executable.

## Host checks

These checks do not require Windows or Pillow:

```sh
python3 scripts/test_xbox_round1.py
python3 scripts/xbox_preflight_audit.py --root . --scorecard
c++ -std=c++17 -Wall -Wextra -Werror -Ixbox -I. \
  xbox/ui/tests/test_ui_model.cpp -o /tmp/if2_model_tests
/tmp/if2_model_tests
```

The preflight scans UWP patterns only in `xbox/`; vendored desktop runtime sources are not misclassified as part of this target. The host audit separately checks the complete tree for payload/signing files and verifies asset hashes. GitHub Actions runs these checks and a real Windows UWP compile/link/import/package job.

To regenerate the original procedural artwork (optional; committed PNG/JPEG files are used by CI):

```sh
python3 -m pip install pillow
python3 xbox/Assets/generate_assets.py
```

To regenerate the C palette mirror after editing `xbox/ui/ui_theme.h`:

```sh
python3 xbox/ui/gen_theme_c.py
```

## Round 2 boundary

Round 2 will separately adapt and test the UWP guest runtime. It will need your own legally obtained game/update input and a new hardware validation pass. No PPU/SPU execution, ISO mounting, save backup/restore, shader-cache management, direct boot, or gameplay success is claimed by Round 1.

---

## العربية — النسخة الأولى من Xbox

هذا الفرع يوفّر نسخة أولية مستقلة من واجهة Xbox Series X|S Dev Mode (UWP) لتشغيل **inFAMOUS 2 Recomp**. تعمل نسخة Round 1 داخل AppContainer ولا تربط بيئة PS3 أو تنفّذ كود اللعبة. سيتم التعامل مع تشغيل بيئة اللعبة بشكل منفصل في Round 2.

لا تتضمن المستودع ملفات اللعبة أو البرامج الثابتة أو ملفات PRX أو صور الأقراص أو شهادات التوقيع أو المفاتيح الخاصة. يجب توفير نسخة قانونية خاصة بك عند الحاجة إليها في Round 2.

تتضمن النسخة الأولى واجهة Xbox وتحكمًا ولوحة مفاتيح، وفحصًا محدودًا للتخزين عبر واجهات AppContainer، وإعدادات `if2.ini` العشر، ودعم English والعربية، ودليل إعداد من خمسة فصول، وسجل `if2_boot.log`، وصور حزمة أصلية. نجاح الفحص يعني نجاح فحص الواجهة فقط، **وليس تشغيل اللعبة**.

أوفر متطلبات البناء والاختبار في القسم الإنجليزي أعلاه. حزمة CI تنتج `.appx` غير موقّع؛ يجب توقيعها بشهادة Dev Mode الخاصة بك قبل التثبيت. لم يتم تثبيتها أو تشغيلها على جهاز Xbox في هذه البيئة.
