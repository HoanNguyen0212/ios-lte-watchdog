# Changelog

## v0.1.0 (2026-12-23) — Prerelease

- Initial standalone Dopamine rootless LaunchDaemon + CLI (`com.hoan.ltewatchdog`).
- Pure C99 deterministic FSM (`core/lte_watchdog_fsm.{h,c}`) supporting `HOLD` and `RELEASE` modes, Airplane Mode safety, CallKit voice-call protection, handover blip debounce, exponential backoff (`60->120->240->300s`), and crash-recovery lock marker.
- Defensive dynamic iOS 15.8.8 bridge (`daemon/CTRadioBridge.{h,m}`) using `dlopen`/`dlsym`/`NSClassFromString` with ABI checks and privacy-safe 256 KB rotating logs.
- CLI subcommands: `--daemon`, `status`, `probe`, `kick`, `lock-lte`, `auto [--quiet]`, `version`/`--version`.
- Debian maintainer scripts (`postinst`, `prerm`, `postrm`) following Dopamine rootless bounded `launchctl` pattern with automatic restore-to-Automatic before unload.
- Unit tests (`tests/test_lte_watchdog_fsm.c`), verification script (`tests/check.sh`), and macOS-15 Theos CI workflow (`.github/workflows/build.yml`).
- Note: built and unit-tested in CI; ready for safe parked-car testing on live iPhone SE 1 (iOS 15.8.8).
