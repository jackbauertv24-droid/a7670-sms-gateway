# a7670-sms-gateway

Firmware for the **Waveshare ESP32-S3-A7670E-4G** that turns it into an SMS gateway: every SMS the SIM
receives is stored on the board, and (from milestone 3) forwarded to the channels you choose. Managed from an
admin page on the board's own Wi-Fi; updates itself from this repository's signed releases.

Spin-off of [esp32-portal-bridge](https://github.com/jackbauertv24-droid/esp32-portal-bridge), keeping only the
SMS features and applying its lessons (internal-RAM budget, private-by-design reports).

## Status by milestone

| # | Milestone | State |
|---|---|---|
| 1 | SMS store and manager, admin page with first-run setup, Wi-Fi with 4G fallback, **signed OTA** (dev mode by default), memory guard | done (v0.1.0) |
| 2 | Automatic log upload to a private repository (masked, never SMS text); admin page also at `smsgateway.local` on the home Wi-Fi | done (v0.2.0) |
| 3 | Forwarding: Telegram and email, with queue, rules and templates | planned |
| 4 | Forwarding: signed webhook and MQTT | planned |
| 5 | Forwarding: ntfy, Pushover, Bark, Gotify, Discord, Slack, SMS to another number | planned |
| 6 | SIM extras: prepaid keep-alive, USSD balance, missed-call alerts, daily health message | planned |

## Updates

The board reads `manifest.json` of the latest release here and installs newer builds per **Settings > Updates**:

| Mode | Checks | Installs |
|---|---|---|
| `dev` (default) | every 60 s on Wi-Fi | at once |
| `auto` | hourly | at once |
| `nightly` | every 6 h | in a 2-hour night window |
| `notify` | every 6 h | when you press Install |
| `off` | never | manually (file upload) |

On 4G, checks happen at most every 60 minutes (configurable): each check costs about 10 KB.

Every image is **signed** (RSA-3072, ESP-IDF Secure Boot V2 scheme, without burning eFuses). A board only accepts
an update signed with the same key as the firmware it runs; the key is a repository secret and never in the code.
A new version must run for a minute before it is confirmed; if it does not, the bootloader goes back to the
previous one and the board skips that build.

## First install (USB cable, once)

1. Board switches: **4G ON**, **USB hub ON**, **USB route OFF** (modem USB to the ESP32, for 4G data).
2. Flash `a7670-sms-gateway-<version>-full.bin` at address **0x0** (Espressif Flash Download Tool, UART mode,
   or https://espressif.github.io/esptool-js/). Settings survive later cable flashes.
3. Join Wi-Fi **SMSGateway-XXXX** (password `smsgateway`), open `http://10.77.77.1` or `http://smsgateway.local`,
   log in as `admin` / `smsgateway`, set your own passwords.
4. **Settings > Internet**: your Wi-Fi; 4G data is the fallback.

## Automatic log upload

The board can upload its diagnostics by itself to a **private** GitHub repository of yours: a full report after
every start (including the last crash, if any), then only the new log lines, every 15 minutes on Wi-Fi and every
60 minutes on 4G. Set it under **Settings > Logs**:

1. Create a private repository just for logs. Do not use a repository that holds anything else (such as a
   signing key): the token below can read everything in it.
2. Create a fine-grained token: *Repository access* = only that repository, *Permissions > Contents* = read and
   write. Nothing else.
3. Enter `owner/name` and the token, then **Save**. The first upload starts at once; **Status > Firmware** shows
   the result.

The same masking as the report applies; SMS text is never logged.

## Mobile network APN

LTE registration carries a data APN, and a network denies registration outright when that APN is wrong for the SIM. The modem stores the APN in its own memory across restarts and SIM changes, so a value left by other firmware or another SIM can block every network. With the APN setting empty (automatic), the gateway keeps the modem's APN while it registers; when the network denies registration it tries, a minute each, the APN that last worked for that SIM's network, the APN Android lists for it, and a blank APN (the network's default). The APN that registers is remembered per network. The table comes from Android's carrier database (LineageOS `android_vendor_apn`, Apache-2.0); refresh it with `tools/gen_apn_table.sh`.

## Privacy

Reports mask phone numbers, IMEI and SIM ids, MAC addresses and Wi-Fi names, and never include SMS text.
Nothing about a person, carrier or network is built into the firmware.

## Repository layout

- `firmware/` ESP-IDF 5.5 project (`main/` modules, `core/` plain C shared with the host tests, `main/www/` admin page)
- `tests/` host tests run in CI (PDU decoder and encoder, text helpers, call notifications, redaction)
- `.github/workflows/build.yml` tests, signed build, signature and memory checks, releases with `manifest.json`
