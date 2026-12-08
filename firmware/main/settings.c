#include "settings.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "devlog.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

typedef enum { T_STR, T_SECRET, T_INT, T_BOOL, T_ENUM } ctype_t;

typedef struct {
  const char *key;    // NVS key, max 15 chars
  const char *group;  // admin page section; "internal" is hidden
  const char *label;
  const char *help;
  ctype_t type;
  const char *def;
  int min, max;         // INT: value range; STR/SECRET: length range
  const char *options;  // ENUM: "a|b|c"; STR: format "ip", "mac", "digits", "url" or NULL
  bool reboot;          // takes effect after a restart
} def_t;


static const def_t DEFS[] = {
    // Admin page and the board's own Wi-Fi (for the admin page only; it shares no internet)
    {"adm_pass", "Admin", "Admin password", "User name is always admin. 8+ characters.", T_SECRET, "smsgateway", 8, 64, NULL, false},
    {"adm_up", "Admin", "Allow the admin page from the upstream Wi-Fi", "Off: this page opens only on the board's own Wi-Fi, so the password and messages never cross your home or office network. The page itself is plain HTTP.", T_BOOL, "1", 0, 0, NULL, false},
    {"ap_ssid", "Admin", "Board Wi-Fi name", "The board's own Wi-Fi, used to reach this page.", T_STR, "", 1, 32, NULL, true},
    {"ap_pass", "Admin", "Board Wi-Fi password", "WPA2, 8 to 63 characters.", T_SECRET, "smsgateway", 8, 63, NULL, true},
    {"ap_hidden", "Admin", "Hide the board's Wi-Fi name", NULL, T_BOOL, "0", 0, 0, NULL, true},
    {"ap_chan", "Admin", "Channel", "Used only without an upstream Wi-Fi; otherwise it follows the upstream channel.", T_INT, "6", 1, 13, NULL, true},
    {"ap_ip", "Admin", "Admin address", "http://smsgateway.local/ also works. If an upstream Wi-Fi uses the same range, the board moves to a spare one and says so.", T_STR, "10.77.77.1", 7, 15, "ip", true},
    // Internet
    {"w1_ssid", "Internet", "Wi-Fi 1 name", "Tried first. 2.4 GHz only.", T_STR, "", 0, 32, NULL, false},
    {"w1_pass", "Internet", "Wi-Fi 1 password", "Empty for open networks.", T_SECRET, "", 0, 63, NULL, false},
    {"w2_ssid", "Internet", "Wi-Fi 2 name", NULL, T_STR, "", 0, 32, NULL, false},
    {"w2_pass", "Internet", "Wi-Fi 2 password", NULL, T_SECRET, "", 0, 63, NULL, false},
    {"w3_ssid", "Internet", "Wi-Fi 3 name", NULL, T_STR, "", 0, 32, NULL, false},
    {"w3_pass", "Internet", "Wi-Fi 3 password", NULL, T_SECRET, "", 0, 63, NULL, false},
    {"lte_en", "Internet", "4G data as fallback", "Used only when no Wi-Fi works. Needs the USB DIP switch set to modem <-> ESP32 and a SIM with data.", T_BOOL, "1", 0, 0, NULL, true},
    {"apn", "Internet", "APN", "Empty = automatic: the modem's APN while it works, else the last one that worked, Android's APN for the SIM's network, or blank.", T_STR, "", 0, 63, NULL, true},
    {"apn_user", "Internet", "APN user", NULL, T_STR, "", 0, 63, NULL, true},
    {"apn_pass", "Internet", "APN password", NULL, T_SECRET, "", 0, 63, NULL, true},
    {"probe_url", "Internet", "Internet check URL", "Plain-HTTP URL that answers 204 when there is internet.", T_STR, "http://connectivitycheck.gstatic.com/generate_204", 10, 200, "url", false},
    {"probe_s", "Internet", "Check interval (s)", NULL, T_INT, "60", 15, 3600, NULL, false},
    // SIM and SMS
    {"sim_pin", "SIM and SMS", "SIM PIN", "Only if the SIM asks for one.", T_SECRET, "", 0, 8, "digits", true},
    {"ph_cc", "SIM and SMS", "Country code", "Digits only, e.g. 852. Used to group conversations.", T_STR, "852", 1, 4, "digits", false},
    {"sms_poll_s", "SIM and SMS", "Check SIM for new SMS every (s)", NULL, T_INT, "15", 5, 600, NULL, false},
    {"sms_del", "SIM and SMS", "Remove from SIM after saving on the board", "Messages are only removed after they are safely written to the board's flash.", T_BOOL, "1", 0, 0, NULL, false},
    {"otp_min", "SIM and SMS", "Login code length min", "Codes in this length range are highlighted.", T_INT, "4", 3, 10, NULL, false},
    {"otp_max", "SIM and SMS", "Login code length max", NULL, T_INT, "8", 3, 12, NULL, false},
    {"otp_sender", "SIM and SMS", "Login code SMS sender contains", "Empty = any sender.", T_STR, "", 0, 40, NULL, false},
    {"otp_kw", "SIM and SMS", "Login code SMS text contains", "Empty = any text.", T_STR, "", 0, 40, NULL, false},
    // Forwarding (forward.c): every saved SMS goes to each enabled channel
    {"fw_on", "Forwarding", "Forward SMS", "Master switch for all channels below. Nothing is lost while a channel or the internet is down: it catches up afterwards.", T_BOOL, "1", 0, 0, NULL, false},
    {"fw_only_otp", "Forwarding", "Only SMS with a login code", "Uses the login code rule under SIM and SMS.", T_BOOL, "0", 0, 0, NULL, false},
    {"fw_allow", "Forwarding", "Only from senders containing", "Comma-separated, e.g. HSBC, 852. Empty = every sender.", T_STR, "", 0, 200, NULL, false},
    {"fw_block", "Forwarding", "Never from senders containing", "Comma-separated.", T_STR, "", 0, 200, NULL, false},
    {"fw_alerts", "Forwarding", "Board alerts too", "Things to act on, sent at once: SIM problem, mobile network or internet lost, low battery, crashes, failed updates.", T_BOOL, "1", 0, 0, NULL, false},
    {"fw_routine", "Forwarding", "Routine board messages", "Updates installed, Wi-Fi and 4G switching and the like: summary = counted in the daily status message; each = sent one by one (many messages); off = admin page only.", T_ENUM, "summary", 0, 0, "summary|each|off", false},
    {"fw_daily", "Forwarding", "Daily status message at (hour)", "Local time 0 to 23, so you notice if the board goes quiet. Carries the summary of routine messages. -1 = off. Needs Board alerts.", T_INT, "9", -1, 23, NULL, false},
    {"fw_name", "Forwarding", "Board name in messages", "Empty = the board's Wi-Fi name.", T_STR, "", 0, 32, NULL, false},
    {"tg_on", "Telegram", "Send to Telegram", NULL, T_BOOL, "0", 0, 0, NULL, false},
    {"tg_token", "Telegram", "Bot token", "In Telegram, talk to @BotFather: /newbot, then copy the token it gives.", T_SECRET, "", 0, 100, NULL, false},
    {"tg_chat", "Telegram", "Chat id", "Send any message to your bot, save the token, then press Find my chat id. Group ids start with -.", T_STR, "", 0, 32, NULL, false},
    {"em_on", "Email", "Send by email", NULL, T_BOOL, "0", 0, 0, NULL, false},
    {"em_host", "Email", "SMTP server", "Gmail: smtp.gmail.com. Outlook: smtp-mail.outlook.com (port 587).", T_STR, "smtp.gmail.com", 0, 64, NULL, false},
    {"em_port", "Email", "Port", "465 = TLS from the start (Gmail); 587 = STARTTLS (Outlook).", T_INT, "465", 1, 65535, NULL, false},
    {"em_user", "Email", "User name", "Usually your full email address.", T_STR, "", 0, 100, NULL, false},
    {"em_pass", "Email", "Password", "Gmail and Outlook need an app password (2-step verification on), not your normal password.", T_SECRET, "", 0, 100, NULL, false},
    {"em_from", "Email", "From address", "Empty = the user name.", T_STR, "", 0, 100, NULL, false},
    {"em_to", "Email", "Send to", "One or more addresses, comma-separated.", T_STR, "", 0, 200, NULL, false},
    {"wh_on", "Webhook", "Send to a webhook", NULL, T_BOOL, "0", 0, 0, NULL, false},
    {"wh_url", "Webhook", "URL", "Receives a JSON POST per SMS or alert. Use https.", T_STR, "", 0, 250, "url", false},
    {"wh_secret", "Webhook", "Signing secret", "If set, each request has X-Signature: sha256=<HMAC-SHA256 of the body with this secret>.", T_SECRET, "", 0, 100, NULL, false},
    {"nt_on", "ntfy", "Send to ntfy", "Push notifications in a browser or the ntfy app; no account needed.", T_BOOL, "0", 0, 0, NULL, false},
    {"nt_server", "ntfy", "Server", NULL, T_STR, "https://ntfy.sh", 0, 120, "url", false},
    {"nt_topic", "ntfy", "Topic", "Anyone who knows the topic can read it: use a long random name. Subscribe at <server>/<topic>.", T_STR, "", 0, 64, NULL, false},
    {"nt_token", "ntfy", "Access token", "Only for protected topics or your own server.", T_SECRET, "", 0, 100, NULL, false},
    {"bk_on", "Bark", "Send to Bark (iOS)", "Push notifications on iPhone with the Bark app.", T_BOOL, "0", 0, 0, NULL, false},
    {"bk_server", "Bark", "Server", "Bark's server, or your own bark-server.", T_STR, "https://api.day.app", 0, 120, "url", false},
    {"bk_key", "Bark", "Device key", "In the Bark app: the part after the server address in the example URL (https://api.day.app/<this>/...).", T_SECRET, "", 0, 64, NULL, false},
    {"bk_enc", "Bark", "Encryption", "Must match Bark app > Push Encryption: same algorithm, mode CBC, padding PKCS7. The IV in the app can be any 16 characters: the board sends a fresh random IV with every message.", T_ENUM, "aes256-cbc", 0, 0, "off|aes256-cbc|aes192-cbc|aes128-cbc", false},
    {"bk_ekey", "Bark", "Encryption key", "Exactly 32 characters for AES-256 (24 for AES-192, 16 for AES-128); the same key as in the Bark app.", T_SECRET, "", 0, 32, NULL, false},
    // Firmware updates
    {"ota_mode", "Updates", "Update mode", "dev = check every few seconds/minutes and install at once (default, for development); auto = check hourly, install at once; nightly = install in the night window; notify = only tell; off = never check. Only updates signed by the project's key are accepted; a version that fails to start is rolled back and skipped.", T_ENUM, "dev", 0, 0, "dev|auto|nightly|notify|off", false},
    {"ota_dev_s", "Updates", "dev mode: check every (s) on Wi-Fi", NULL, T_INT, "60", 30, 3600, NULL, false},
    {"ota_4g_min", "Updates", "Check at most every (min) on 4G", "Each check costs about 10 KB (secure connection set-up), so on 4G checks are slower.", T_INT, "60", 10, 1440, NULL, false},
    {"ota_night", "Updates", "nightly: window start (hour)", "Updates install between this hour and two hours later (local time).", T_INT, "3", 0, 23, NULL, false},
    {"ota_url", "Updates", "Update manifest URL", "Release asset of the public repository.", T_STR, "https://github.com/jackbauertv24-droid/a7670-sms-gateway/releases/latest/download/manifest.json", 10, 250, "url", false},
    // Logs
    {"lg_repo", "Logs", "Log repository", "Private GitHub repository (owner/name) the board uploads its masked logs to. Empty = off.", T_STR, "", 0, 100, NULL, false},
    {"lg_token", "Logs", "GitHub token", "Fine-grained token for that repository only, with Contents: read and write. Never use the repository that holds the signing key.", T_SECRET, "", 0, 200, NULL, false},
    {"lg_wifi_min", "Logs", "Upload every (min) on Wi-Fi", "A full report after every start, then only new log lines.", T_INT, "15", 5, 1440, NULL, false},
    {"lg_4g_min", "Logs", "Upload every (min) on 4G", NULL, T_INT, "60", 15, 1440, NULL, false},
    // Device
    {"tz", "Device", "Time zone (POSIX)", "HKT-8 for Hong Kong.", T_STR, "HKT-8", 1, 40, NULL, true},
    {"ntp", "Device", "Time server", "If blocked, the clock is set from the internet check instead.", T_STR, "pool.ntp.org", 1, 64, NULL, true},
    {"led_bri", "Device", "LED brightness", "0 = off.", T_INT, "24", 0, 255, NULL, false},
    // Internal
    {"setup_done", "internal", "", NULL, T_BOOL, "0", 0, 0, NULL, false},
};
#define N_DEFS (sizeof(DEFS) / sizeof(DEFS[0]))

static char *vals[N_DEFS];
static char *runtime_def[N_DEFS];
static SemaphoreHandle_t mtx;

static int find(const char *key) {
  for (size_t i = 0; i < N_DEFS; i++)
    if (!strcmp(DEFS[i].key, key)) return (int)i;
  return -1;
}

static const char *default_of(int i) { return runtime_def[i] ? runtime_def[i] : DEFS[i].def; }

static void put(int i, const char *v) {
  free(vals[i]);
  vals[i] = strdup(v);
}

void cfg_init(void) {
  mtx = xSemaphoreCreateMutex();
  nvs_handle_t h;
  bool open = nvs_open("cfg", NVS_READONLY, &h) == ESP_OK;
  for (size_t i = 0; i < N_DEFS; i++) {
    char buf[300];
    size_t len = sizeof(buf);
    if (open && nvs_get_str(h, DEFS[i].key, buf, &len) == ESP_OK) put((int)i, buf);
    else put((int)i, DEFS[i].def);
  }
  if (open) nvs_close(h);
}

void cfg_set_runtime_default(const char *key, const char *value) {
  int i = find(key);
  if (i < 0) return;
  free(runtime_def[i]);
  runtime_def[i] = strdup(value);
  if (!vals[i][0] || !strcmp(vals[i], DEFS[i].def)) put(i, value);
}

void cfg_get(const char *key, char *out, size_t cap) {
  int i = find(key);
  if (!cap) return;
  out[0] = 0;
  if (i < 0) {
    devlog("cfg: unknown key %s", key);
    return;
  }
  xSemaphoreTake(mtx, portMAX_DELAY);
  snprintf(out, cap, "%s", vals[i]);
  xSemaphoreGive(mtx);
}

int cfg_int(const char *key) {
  char b[32];
  cfg_get(key, b, sizeof(b));
  return atoi(b);
}

bool cfg_bool(const char *key) {
  char b[8];
  cfg_get(key, b, sizeof(b));
  return b[0] == '1';
}

bool cfg_is(const char *key, const char *value) {
  char b[64];
  cfg_get(key, b, sizeof(b));
  return !strcmp(b, value);
}

static bool valid_ip(const char *s) {
  int a, b, c, d;
  char tail;
  return sscanf(s, "%d.%d.%d.%d%c", &a, &b, &c, &d, &tail) == 4 && a >= 0 && a < 256 && b >= 0 && b < 256 &&
         c >= 0 && c < 256 && d > 0 && d < 255;
}

static bool valid_mac(const char *s) {
  unsigned m[6];
  char tail;
  return sscanf(s, "%x:%x:%x:%x:%x:%x%c", &m[0], &m[1], &m[2], &m[3], &m[4], &m[5], &tail) == 6;
}

// Normalises (booleans to "1"/"0") into `norm` and validates.
static esp_err_t validate(int i, const char *v, char *norm, size_t ncap, char *err, size_t ecap) {
  const def_t *d = &DEFS[i];
  snprintf(norm, ncap, "%s", v);
  switch (d->type) {
    case T_BOOL:
      if (!strcmp(v, "1") || !strcasecmp(v, "true") || !strcasecmp(v, "on")) snprintf(norm, ncap, "1");
      else if (!strcmp(v, "0") || !strcasecmp(v, "false") || !strcasecmp(v, "off") || !v[0]) snprintf(norm, ncap, "0");
      else goto bad;
      return ESP_OK;
    case T_INT: {
      char *end;
      long n = strtol(v, &end, 10);
      if (!v[0] || *end || n < d->min || n > d->max) {
        snprintf(err, ecap, "%s: whole number from %d to %d", d->label, d->min, d->max);
        return ESP_ERR_INVALID_ARG;
      }
      return ESP_OK;
    }
    case T_ENUM: {
      size_t vl = strlen(v);
      for (const char *o = d->options; *o;) {
        size_t ol = strcspn(o, "|");
        if (ol == vl && !strncmp(o, v, vl)) return ESP_OK;
        o += ol + (o[ol] ? 1 : 0);
      }
      snprintf(err, ecap, "%s: one of %s", d->label, d->options);
      return ESP_ERR_INVALID_ARG;
    }
    case T_STR:
    case T_SECRET: {
      int len = (int)strlen(v);
      if (len == 0 && d->min > 0) goto bad;
      if (len && (len < d->min || len > d->max)) {
        snprintf(err, ecap, "%s: %d to %d characters", d->label, d->min, d->max);
        return ESP_ERR_INVALID_ARG;
      }
      if (len && d->options) {
        if (!strcmp(d->options, "ip") && !valid_ip(v)) goto bad;
        if (!strcmp(d->options, "mac") && !valid_mac(v)) goto bad;
        if (!strcmp(d->options, "url") && strncmp(v, "http://", 7) && strncmp(v, "https://", 8)) goto bad;
        if (!strcmp(d->options, "decimal")) {
          char *end;
          double x = strtod(v, &end);
          if (*end || x < 0) goto bad;
        }
        if (!strcmp(d->options, "pin6")) {
          if (len != 6) goto bad;
          for (const char *p = v; *p; p++)
            if (!isdigit((unsigned char)*p)) goto bad;
        }
        if (!strcmp(d->options, "dtmf"))
          for (const char *p = v; *p; p++)
            if (!isdigit((unsigned char)*p) && *p != '*' && *p != '#') goto bad;
        if (!strcmp(d->options, "digits"))
          for (const char *p = v; *p; p++)
            if (!isdigit((unsigned char)*p)) goto bad;
      }
      return ESP_OK;
    }
  }
bad:
  snprintf(err, ecap, "%s: invalid value", d->label);
  return ESP_ERR_INVALID_ARG;
}

esp_err_t cfg_set(const char *key, const char *value, char *err, size_t errcap) {
  int i = find(key);
  if (i < 0) {
    snprintf(err, errcap, "unknown setting %s", key);
    return ESP_ERR_NOT_FOUND;
  }
  if (DEFS[i].type == T_SECRET && !strcmp(value, CFG_SECRET_MASK)) return ESP_OK;
  char norm[300];
  esp_err_t e = validate(i, value, norm, sizeof(norm), err, errcap);
  if (e != ESP_OK) return e;
  xSemaphoreTake(mtx, portMAX_DELAY);
  put(i, norm);
  xSemaphoreGive(mtx);
  return ESP_OK;
}

esp_err_t cfg_commit(void) {
  nvs_handle_t h;
  esp_err_t e = nvs_open("cfg", NVS_READWRITE, &h);
  if (e != ESP_OK) return e;
  xSemaphoreTake(mtx, portMAX_DELAY);
  for (size_t i = 0; i < N_DEFS && e == ESP_OK; i++) e = nvs_set_str(h, DEFS[i].key, vals[i]);
  xSemaphoreGive(mtx);
  if (e == ESP_OK) e = nvs_commit(h);
  nvs_close(h);
  return e;
}

void cfg_reset_all(void) {
  xSemaphoreTake(mtx, portMAX_DELAY);
  for (size_t i = 0; i < N_DEFS; i++) put((int)i, default_of((int)i));
  xSemaphoreGive(mtx);
}

static const char *type_name(ctype_t t) {
  switch (t) {
    case T_SECRET: return "secret";
    case T_INT: return "int";
    case T_BOOL: return "bool";
    case T_ENUM: return "enum";
    default: return "str";
  }
}

cJSON *cfg_schema_json(void) {
  cJSON *arr = cJSON_CreateArray();
  for (size_t i = 0; i < N_DEFS; i++) {
    const def_t *d = &DEFS[i];
    if (!strcmp(d->group, "internal")) continue;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "key", d->key);
    cJSON_AddStringToObject(o, "group", d->group);
    cJSON_AddStringToObject(o, "label", d->label);
    if (d->help) cJSON_AddStringToObject(o, "help", d->help);
    cJSON_AddStringToObject(o, "type", type_name(d->type));
    cJSON_AddStringToObject(o, "def", d->type == T_SECRET ? "" : default_of((int)i));
    cJSON_AddNumberToObject(o, "min", d->min);
    cJSON_AddNumberToObject(o, "max", d->max);
    if (d->options) cJSON_AddStringToObject(o, "options", d->options);
    cJSON_AddBoolToObject(o, "reboot", d->reboot);
    cJSON_AddItemToArray(arr, o);
  }
  return arr;
}

cJSON *cfg_values_json(bool include_secrets) {
  cJSON *o = cJSON_CreateObject();
  xSemaphoreTake(mtx, portMAX_DELAY);
  for (size_t i = 0; i < N_DEFS; i++) {
    const char *v = vals[i];
    if (DEFS[i].type == T_SECRET && !include_secrets) v = v[0] ? CFG_SECRET_MASK : "";
    cJSON_AddStringToObject(o, DEFS[i].key, v);
  }
  xSemaphoreGive(mtx);
  return o;
}

esp_err_t cfg_apply_json(const cJSON *obj, bool *reboot, char *err, size_t errcap) {
  if (reboot) *reboot = false;
  // Validate everything first so a bad value leaves nothing half-applied.
  const cJSON *it;
  cJSON_ArrayForEach(it, obj) {
    int i = find(it->string);
    if (i < 0) continue;  // ignore unknown keys (older/newer backups)
    char norm[300];
    const char *v = cJSON_IsString(it) ? it->valuestring : cJSON_IsTrue(it) ? "1" : cJSON_IsFalse(it) ? "0" : NULL;
    char num[24];
    if (!v && cJSON_IsNumber(it)) {
      snprintf(num, sizeof(num), "%d", it->valueint);
      v = num;
    }
    if (!v) continue;
    if (DEFS[i].type == T_SECRET && !strcmp(v, CFG_SECRET_MASK)) continue;
    esp_err_t e = validate(i, v, norm, sizeof(norm), err, errcap);
    if (e != ESP_OK) return e;
  }
  cJSON_ArrayForEach(it, obj) {
    int i = find(it->string);
    if (i < 0) continue;
    const char *v = cJSON_IsString(it) ? it->valuestring : cJSON_IsTrue(it) ? "1" : cJSON_IsFalse(it) ? "0" : NULL;
    char num[24];
    if (!v && cJSON_IsNumber(it)) {
      snprintf(num, sizeof(num), "%d", it->valueint);
      v = num;
    }
    if (!v || (DEFS[i].type == T_SECRET && !strcmp(v, CFG_SECRET_MASK))) continue;
    char norm[300], e2[8];
    validate(i, v, norm, sizeof(norm), e2, sizeof(e2));
    xSemaphoreTake(mtx, portMAX_DELAY);
    bool changed = strcmp(vals[i], norm) != 0;
    if (changed) put(i, norm);
    xSemaphoreGive(mtx);
    if (changed && DEFS[i].reboot && reboot) *reboot = true;
  }
  return cfg_commit();
}
