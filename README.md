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
| 3 | Forwarding to Telegram, email, signed webhook, ntfy and Bark (AES encrypted), with a durable queue, sender filters, board alerts and a daily status message; automatic APN | done (v0.3.0; Bark v0.3.1) |
| 4 | Forwarding: MQTT | planned |
| 5 | Forwarding: Pushover, Gotify, Discord, Slack, SMS to another number | planned |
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
A new version is on trial until it has run for 10 minutes and read the release manifest. If it restarts before that
(crash, power loss), or cannot check for updates within 45 minutes, the bootloader goes back to the
previous one and the board skips that build.

**Connection watchdog.** The board counts real traffic as proof of internet: update checks, log uploads,
forwarded messages. After 20 minutes without any, it checks the release URL (or, if GitHub is down, Cloudflare) itself, every
5 minutes. If a
network link is up but nothing has reached the internet for 30 minutes, it restarts itself, at most once every
6 hours. If that happens within 24 hours of an update, it goes back to the previous firmware instead and skips
that build, so a release that breaks the connection repairs itself without anyone at the board.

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

## Forwarding

Every SMS saved on the board is sent to each channel switched on under **Settings**: **Telegram** (bot token and
chat id; *Find my chat id* fills it in), **Email** (any SMTP server; port 465 TLS or 587 STARTTLS; Gmail and
Outlook need an app password), **Webhook** (JSON POST, optionally signed with `X-Signature: sha256=<HMAC-SHA256>`)
and **ntfy** (push notifications in a browser or the ntfy app, no account) and **Bark** (iPhone push; with
**push encryption**: AES-256/192/128-CBC, PKCS7, the same key as in the Bark app, a fresh random IV sent with
every message, so neither Bark's server nor Apple can read the SMS). Each channel has a *Send a test* button.

- **Nothing is lost.** Each channel remembers, in flash, the last SMS it delivered; whatever arrives while the
  internet or the service is down is sent afterwards, in order. Failures are retried after 30 s, doubling up to
  30 min; an SMS that still fails after 8 tries is skipped with an alert (it stays on the board).
- **Login codes** are shown on their own line (tap to copy in Telegram).
- **Filters:** only SMS with a login code; only or never from senders containing given text.
- **Board alerts** (on by default), sent at once, only for things worth acting on: SIM problems, mobile network
  lost for 3 min / back, no internet at all for 2 min, 10 min on the 4G backup (and back on Wi-Fi), low battery,
  crashes, failed updates, forwarding given up.
- **Routine board messages** (updates installed, Wi-Fi and 4G switching, planned restarts) are by default only
  counted into the **daily status message** (09:00 by default), e.g. "6x Internet now via 4g, last 14:02";
  they can also be sent one by one or not at all. The admin page lists every event, alerts in bold.
- Switching a channel on starts from new messages; it does not replay the inbox.

Webhook body: `{"type":"sms","device":...,"id":7,"from":"+852...","text":"...","sent":"...","parts":1,"code":"123456"|null,"time":<unix>,"local_time":"..."}`;
alerts have `"type":"event"` and `text`.

The admin page only accepts changes sent by the page itself (a custom header that other web sites cannot add),
so a malicious site cannot use a logged-in browser to change settings or send SMS.
Sender names and message text are shown only as text: a crafted sender name cannot run code in the page
(`tests/test_admin_page.mjs` renders the page with hostile names and runs every button's handler).
The page is plain HTTP. On a network you do not trust, switch off **Settings › Admin › Allow the admin page
from the upstream Wi-Fi**: the page then opens only on the board's own WPA2 Wi-Fi.

SMS storage is crash-safe: deleting a message writes a checked copy first, and a power cut at any step leaves
either the old or the new file, finished at the next start (`tests/test_filerepl.c` cuts the power at every
step). SMS left on the SIM (removal off, or a failed removal) are saved and forwarded once, not on every check.

## Mobile network APN

LTE registration carries a data APN, and a network denies registration outright when that APN is wrong for the SIM. The modem stores the APN in its own memory across restarts and SIM changes, so a value left by other firmware or another SIM can block every network. With the APN setting empty (automatic), the gateway keeps the modem's APN while it registers; when the network denies registration it tries, a minute each, the APN that last worked for that SIM's network, the APN Android lists for it, and a blank APN (the network's default). The APN that registers is remembered per network. The table comes from Android's carrier database (LineageOS `android_vendor_apn`, Apache-2.0); refresh it with `tools/gen_apn_table.sh`.

## Privacy

Reports mask phone numbers, IMEI and SIM ids, MAC addresses and Wi-Fi names, and never include SMS text.
Nothing about a person, carrier or network is built into the firmware.

## Repository layout

- `firmware/` ESP-IDF 5.5 project (`main/` modules, `core/` plain C shared with the host tests, `main/www/` admin page)
- `tests/` host tests run in CI (PDU decoder and encoder, text helpers, call notifications, redaction)
- `.github/workflows/build.yml` tests, signed build, signature and memory checks, releases with `manifest.json`
