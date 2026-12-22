# ios-lte-watchdog

**Version:** `0.1.0` (prerelease — built and unit-tested in CI, ready for safe parked-car testing on iPhone SE 1st gen, iOS 15.8.8, Dopamine rootless)

Standalone Dopamine rootless **LaunchDaemon + CLI** (`com.hoan.ltewatchdog`) preventing iPhone SE 1 (`iPhone8,4`, Qualcomm MDM9625M) from staying stuck on 3G after disabling Airplane Mode inside weak-signal garages/basements while CarPlay apps continuously transfer data.

- **Zero SpringBoard / app injection** — no ElleKit/Substrate tweak, no respring required.
- **Single universal `arm64 + arm64e` binary**: `/var/jb/usr/libexec/lte-watchdogd`
- **CLI symlink**: `/var/jb/usr/bin/lte-watchdog-ctl -> ../libexec/lte-watchdogd`
- **LaunchDaemon plist**: `/var/jb/Library/LaunchDaemons/com.hoan.ltewatchdog.plist`
- **Privacy-safe logging**: `/var/jb/var/log/lte-watchdog.log` (auto-rotated at 256 KB; never logs IMEI, IMSI, ICCID, phone number, cell ID, GPS, or IP).
- **Safety invariants**:
  - Airplane Mode ON → restores Automatic once (if locked), resets backoff, stays quiet (30s idle timer).
  - Airplane Mode OFF → 15s grace window before monitoring.
  - Active voice call (CallKit `CXCallObserver`) → never forces LTE; immediately aborts `FORCING_LTE` back to Automatic.
  - Handover blip immunity → ignores 1–3s transient drops.
  - Automatic rollback on acquire timeout (25s) or HOLD no-service loss (25s) with exponential backoff `60 → 120 → 240 → 300s`.
  - Persistent lock marker (`/var/jb/var/db/lte-watchdog/lock-active`) → crash/reboot recovery restores Automatic immediately on startup.
  - `SIGTERM` / `SIGINT` and `prerm` uninstall always restore CommCenter to **Automatic** before unloading.

## Kiểm tra trước khi cài (Read-Only Probe)

```sh
/var/jb/usr/bin/lte-watchdog-ctl version
/var/jb/usr/bin/lte-watchdog-ctl probe
/var/jb/usr/bin/lte-watchdog-ctl status
```

Lệnh `probe` và `status` **chỉ đọc** (0 ghi xuống CommCenter), giúp kiểm tra toàn bộ framework/symbol/selector trên iOS 15.8.8 thực tế trước khi chạy thử.

## Cài đặt (.deb Dopamine Rootless)

Tải `com.hoan.ltewatchdog_0.1.0_iphoneos-arm64.deb` và `SHA256SUMS` từ GitHub Release `v0.1.0`, xác minh checksum rồi cài:

```sh
sha256sum -c SHA256SUMS
dpkg -i com.hoan.ltewatchdog_0.1.0_iphoneos-arm64.deb
```

Kiểm tra trạng thái LaunchDaemon:

```sh
launchctl print system/com.hoan.ltewatchdog
/var/jb/usr/bin/lte-watchdog-ctl status
tail -n 30 /var/jb/var/log/lte-watchdog.log
```

## Cấu hình (tuỳ chọn)

Đường dẫn: `/var/jb/var/mobile/Library/Preferences/com.hoan.ltewatchdog.plist`
Daemon tự đọc lại cấu hình mỗi 30 giây.

| Key | Default | Ý nghĩa |
|---|---:|---|
| `enabled` | `true` | Bật/tắt watchdog (khi `false` tự trả về Automatic) |
| `mode` | `HOLD` | `HOLD` (giữ LTE, tự rollback nếu mất sóng 25s) hoặc `RELEASE` (ổn định 15s rồi trả Automatic) |
| `grace_sec` | `15` | Chờ sau khi khởi động hoặc tắt Airplane Mode |
| `stuck_3g_sec` | `20` | Thời gian dính 3G/2G liên tục trước khi nudge LTE |
| `lte_acquire_timeout_sec` | `25` | Timeout chờ LTE trước khi rollback về Automatic |
| `hold_no_service_rollback_sec` | `25` | Mất LTE liên tục trong `HOLD` sẽ rollback về Automatic |
| `release_stable_sec` | `15` | Trong `RELEASE`, giữ LTE đủ 15s rồi trả Automatic |
| `backoff_initial_sec` | `60` | Backoff lần lỗi đầu |
| `backoff_max_sec` | `300` | Backoff tối đa |
| `blip_debounce_sec` | `3` | Bỏ qua chập chờn sóng ngắn khi handover |

## Gỡ cài đặt & Khôi phục khẩn cấp (Emergency Reset)

Gỡ cài đặt chuẩn (tự chạy `lte-watchdog-ctl auto --quiet` trước khi `bootout`):

```sh
dpkg -r com.hoan.ltewatchdog
# Hoặc xoá cả log & config:
dpkg --purge com.hoan.ltewatchdog
```

Khôi phục khẩn cấp về **Automatic** thủ công:

```sh
/var/jb/usr/bin/lte-watchdog-ctl auto
launchctl bootout system/com.hoan.ltewatchdog
```

Nếu cần reset mạng hoàn toàn mà không còn binary: bật rồi tắt Airplane Mode hoặc reboot userspace.

## CoreTelephony / Private API Symbols Used

Verified against `theos/sdks` `iPhoneOS15.6.sdk` TBDs and resolved dynamically via `dlopen`/`dlsym`:

- `_CTServerConnectionCreate` (`__CTServerConnectionCreate`)
- `_CTServerConnectionSetRATSelection` (`__CTServerConnectionSetRATSelection`)
- `_CTServerConnectionGetRATSelection` (`__CTServerConnectionGetRATSelection`, optional diagnostic)
- `kCTRegistrationRATSelection6` (LTE) / `kCTRegistrationRATSelection7` (Automatic)
- `CTTelephonyNetworkInfo` (`serviceCurrentRadioAccessTechnology`, `CTServiceRadioAccessTechnologyDidChangeNotification`)
- `CoreTelephonyClient` (optional read-only ABI-checked diagnostics: `getSubscriptionInfoWithError:`, `getCurrentDataSubscriptionContextSync:`, `getRegistrationStatus:error:`, `getIMSRegistrationStatus:error:`)
- `AppSupport.framework`: `RadiosPreferences` (`airplaneMode`, `refresh`, `setDelegate:`, `RadiosPreferencesAirplaneModeDidChangeNotification`) with plist fallback `/var/preferences/SystemConfiguration/com.apple.radios.plist`
- `CallKit.framework`: `CXCallObserver` (`calls`, `hasEnded`, `setDelegate:queue:`)

## Development & Tests

```sh
sh tests/check.sh
```

Checks run C99 `-std=c99 -Wall -Wextra -Werror -pedantic` unit tests, shell syntax checks, plist validation, `VERSION` consistency, and a PII/secret scan.
