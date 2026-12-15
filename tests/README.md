# VCS Automated QA & Unit Tests (`tests/`)

Lightweight, zero-disc tests for VCS's toolchain, QA scripts, and static architecture rules.

```powershell
python -m unittest discover -s tests -v
```

For C++ runtime & recompiler tests (`ps2xTest`), configure CMake with `-DPS2X_BUILD_TEST=ON`:
- `third_party/PS2Recomp/ps2xTest/src/ps2_float_semantics_tests.cpp` (`+-max`, `PEXEW`, `MSKPATH3`, `SPR chain`)
- `third_party/PS2Recomp/ps2xTest/src/ps2_recompiler_tests.cpp` (`register_split`)
- `third_party/PS2Recomp/ps2xIOP/tests/iop_spu2_tests.cpp` (`python tools/build.py --iop-tests`)
- In-binary runtime selftest: `VCS_SELFTEST=1 PS2X_RHI_DEBUG=1` (all 4 RHI backends, hidden mode)
- Launcher selftest: `VCSLauncher.exe --self-test`
