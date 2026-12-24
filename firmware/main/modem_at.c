#include "modem_at.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "board.h"
#include "callparse.h"
#include "devlog.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "events.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "apn_table.h"
#include "logupload.h"
#include "nvs.h"
#include "settings.h"
#include "simseen.h"
#include "sms_pdu.h"
#include "smsstore.h"

#define UART UART_NUM_1

typedef struct {
  bool alive;
  int64_t boot_wait_ms;
  char model[32], revision[48], imei[24], iccid[28], imsi[20], own_number[24];
  char sim[32], oper[40], cpsi[120], cpms[80];
  int csq, reg_cs, reg_eps;
  unsigned urc_count, cmti_count, stored_count, sim_deleted, sim_dups;
  int64_t last_refresh_us;
} mstate_t;

static mstate_t st = {.csq = 99, .reg_cs = -1, .reg_eps = -1};
static SemaphoreHandle_t lock;  // serialises AT traffic and guards `st`
static char rxbuf[2048];
static size_t rxlen;
static volatile bool sms_poll_now;

// ---------- line I/O ----------

static bool looks_like_pdu(const char *l) {
  size_t n = strlen(l);
  if (n < 24) return false;
  for (size_t i = 0; i < n; i++)
    if (!isxdigit((unsigned char)l[i])) return false;
  return true;
}

// 3GPP 24.301 EMM reject causes most likely when a home network refuses a device.
static const char *emm_cause(int c) {
  switch (c) {
    case 2: return "IMSI unknown in HSS";
    case 3: return "illegal UE (device not allowed)";
    case 5: return "IMEI not accepted";
    case 6: return "illegal ME (device/IMEI not allowed)";
    case 7: return "EPS services not allowed (plan/subscription)";
    case 8: return "EPS and non-EPS services not allowed";
    case 11: return "PLMN not allowed";
    case 12: return "tracking area not allowed";
    case 13: return "roaming not allowed in this tracking area";
    case 14: return "EPS services not allowed in this PLMN";
    case 15: return "no suitable cells in tracking area";
    case 17: return "network failure";
    case 22: return "congestion";
    default: return "see 3GPP TS 24.301";
  }
}

// Registration lines carry cell location (TAC/cell id, quoted): masked. With
// mode 3 they also carry the network's reject cause, logged by name.
static void log_reg_line(const char *tag, const char *l) {
  char m[160];
  snprintf(m, sizeof(m), "%s", l);
  // Mask every field of 3+ characters (area code, cell id), quoted or not;
  // the 1-2 digit mode, state and access-technology fields stay readable.
  char *f = strchr(m, ':');
  while (f) {
    char *start = f + 1, *end = strchr(start, ',');
    size_t len = end ? (size_t)(end - start) : strlen(start);
    size_t core = 0;
    for (size_t k = 0; k < len; k++) core += start[k] != ' ' && start[k] != '"';
    if (core >= 3)
      for (size_t k = 0; k < len; k++)
        if (start[k] != ' ' && start[k] != '"') start[k] = '*';
    f = end;
  }
  devlog("%s %s", tag, m);
  int fields = 1;
  for (const char *p = l; *p; p++) fields += *p == ',';
  const char *last = strrchr(l, ',');
  // "+CEREG: [n,]stat,tac,ci,act,cause_type,reject_cause"
  if (!strncmp(l, "+CEREG:", 7) && fields >= 6 && last && last[1] >= '0' && last[1] <= '9') {
    int c = atoi(last + 1);
    if (c > 0) devlog("modem: network reject cause #%d: %s", c, emm_cause(c));
  }
}

static void log_line(const char *tag, const char *l) {
  if (looks_like_pdu(l)) devlog("%s <pdu, %u hex chars>", tag, (unsigned)strlen(l));
  else if (!strncmp(l, "+CEREG:", 7) || !strncmp(l, "+CREG:", 6) || !strncmp(l, "+CGREG:", 7)) log_reg_line(tag, l);
  else devlog("%s %s", tag, l);
}

// Reads one non-empty line into `out` within `wait_ms`. Returns true if found.
static bool read_line(char *out, size_t cap, int wait_ms) {
  int64_t until = esp_timer_get_time() + (int64_t)wait_ms * 1000;
  for (;;) {
    uint8_t c;
    int n = uart_read_bytes(UART, &c, 1, wait_ms > 0 ? pdMS_TO_TICKS(10) : 0);
    if (n == 1) {
      if (c == '\n') {
        while (rxlen && (rxbuf[rxlen - 1] == '\r' || rxbuf[rxlen - 1] == ' ')) rxlen--;
        if (rxlen) {
          size_t k = rxlen < cap - 1 ? rxlen : cap - 1;
          memcpy(out, rxbuf, k);
          out[k] = 0;
          rxlen = 0;
          return true;
        }
      } else if (c != '\r' || rxlen) {
        if (rxlen < sizeof(rxbuf) - 1) rxbuf[rxlen++] = (char)c;
      }
      continue;
    }
    if (wait_ms <= 0 || esp_timer_get_time() >= until) return false;
  }
}

// "*ATREADY" = the modem just (re)started. Several within minutes means it
// browns out when it transmits: a power problem, not a firmware one.
static int64_t boot_t[4];
static unsigned modem_boots;
static int64_t sms_setup_us;  // when to repeat the SMS settings; 0: not needed
static int64_t power_warned_us;
static bool reset_requested;  // the next *ATREADY is our own AT+CRESET, not a power problem
static bool apn_done;         // APN checked (and corrected if needed) since the modem started
static void apn_reset(void);

static void note_modem_boot(void) {
  int64_t now = esp_timer_get_time();
  static bool first_seen;
  apn_reset();
  if (!first_seen && !st.alive) {  // the normal start after power-on
    first_seen = true;
    devlog("modem: started");
    return;
  }
  first_seen = true;
  if (reset_requested) {
    reset_requested = false;
    devlog("modem: restarted (requested by the gateway)");
    return;
  }
  modem_boots++;
  memmove(boot_t, boot_t + 1, sizeof(boot_t) - sizeof(boot_t[0]));
  boot_t[3] = now;
  devlog("modem: restarted by itself (%u times since start)", modem_boots);
  if (boot_t[0] && now - boot_t[0] < 180LL * 1000000 && (!power_warned_us || now - power_warned_us > 600LL * 1000000)) {
    power_warned_us = now;
    event_alert("The modem keeps restarting (4 times in %lld s): its power supply is too weak. Charge or replace the "
               "battery, or use a 5 V 2 A USB supply.", (now - boot_t[0]) / 1000000);
    logupload_soon();
  }
}

static void handle_urc(const char *l) {
  if (strstr(l, "*ATREADY")) {
    note_modem_boot();
    st.alive = false;  // its settings are gone: set it up again at the next check
  }
  // The operator refreshed the SIM: new-SMS notices stop until asked for again.
  if (!strncmp(l, "+REFRESH:", 9)) sms_setup_us = esp_timer_get_time() + 30LL * 1000000;
  st.urc_count++;
  char arg[28];
  call_urc_t cu = call_urc_parse(l, arg, sizeof(arg));
  // Key presses may be a PIN: log that one arrived, never which.
  if (cu == CU_DTMF) devlog("URC <key press>");
  else if (call_urc_maybe_dtmf(l)) {
    char masked[80];
    snprintf(masked, sizeof(masked), "%s", l);
    for (char *p = strchr(masked, ':'); p && *p; p++)
      if (*p >= '0' && *p <= '9') *p = '#';
    devlog("URC unrecognised key report, format: %s", masked);
  } else log_line("URC", l);
  (void)arg;  // call events (missed-call alerts) come in a later milestone
  if (!strncmp(l, "+CMTI:", 6)) {
    st.cmti_count++;
    sms_poll_now = true;
  }
}

static bool is_final(const char *l, bool *ok) {
  if (!strcmp(l, "OK")) {
    *ok = true;
    return true;
  }
  if (!strcmp(l, "ERROR") || !strncmp(l, "+CME ERROR", 10) || !strncmp(l, "+CMS ERROR", 10) ||
      !strcmp(l, "NO CARRIER")) {
    *ok = false;
    return true;
  }
  return false;
}

// Notifications that can arrive in the middle of a command's reply; they are
// handled as notifications instead of being taken as part of the reply.
static bool unsolicited(const char *l, const char *cmd) {
  char a[28];
  call_urc_t cu = call_urc_parse(l, a, sizeof(a));
  if (cu == CU_RING || cu == CU_CLIP || cu == CU_DTMF || cu == CU_MISSED || cu == CU_REC_FULL) return true;
  // Registration reports (modes 2/3) unless this command asked for them.
  if (!strncmp(l, "+CEREG:", 7) && strcmp(cmd, "AT+CEREG?")) return true;
  if (!strncmp(l, "+CREG:", 6) && strcmp(cmd, "AT+CREG?")) return true;
  if (!strncmp(l, "VOICE CALL:", 11) || !strncmp(l, "+CMTI:", 6) || call_urc_maybe_dtmf(l)) return true;
  // A call ending while some other command runs.
  if (!strcmp(l, "NO CARRIER") && strncmp(cmd, "ATD", 3) && strncmp(cmd, "ATA", 3) && strncmp(cmd, "ATH", 3) &&
      strncmp(cmd, "AT+CHUP", 7))
    return true;
  return false;
}

// What the modem is doing right now, readable without the lock, so status
// and reports can say why the modem is busy instead of waiting for it.
static char busy_cmd[48];
static volatile int64_t busy_since_us;

// Status readers wait at most this long; the modem task holds the lock for a
// whole SMS check (up to ~20 s), which must never stall the admin page.
static bool lock_brief(void) { return xSemaphoreTake(lock, pdMS_TO_TICKS(300)) == pdTRUE; }

int64_t modem_busy_ms(void) { return busy_since_us ? (esp_timer_get_time() - busy_since_us) / 1000 : 0; }

// Sends one AT command and returns its reply lines (free them), or NULL if there was
// no memory to keep the reply; *ok_out is the modem's answer either way. The reply is
// always read to its final line, so the next command never sees this one's leftovers.
static char *cmd_locked(const char *cmd, int timeout_ms, bool *ok_out) {
  char line[2048];
  snprintf(busy_cmd, sizeof(busy_cmd), "%.40s", cmd);
  busy_since_us = esp_timer_get_time();
  for (int d = 0; d < 64 && read_line(line, sizeof(line), 0); d++) handle_urc(line);  // bounded: a chattering line must not hold the lock
  devlog("AT> %s", cmd);
  uart_write_bytes(UART, cmd, strlen(cmd));
  uart_write_bytes(UART, "\r", 1);
  // PSRAM first (megabytes free), internal RAM only as a fallback: replies are
  // frequent and internal RAM is the scarce pool.
  size_t cap = 1024, len = 0;
  char *resp = heap_caps_malloc_prefer(cap, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
  bool cut = false;  // no memory to grow: later lines are read but not kept
  if (resp) resp[0] = 0;
  else devlog("AT! no memory for the reply to %.40s; reading it without keeping it", cmd);
  bool ok = false, done = false;
  int64_t until = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
  while (esp_timer_get_time() < until) {
    if (!read_line(line, sizeof(line), 50)) continue;
    if (!strcmp(line, cmd)) continue;  // echo
    if (unsolicited(line, cmd)) {
      handle_urc(line);
      continue;
    }
    log_line("AT<", line);
    if (strstr(line, "*ATREADY")) note_modem_boot();
    bool fin = is_final(line, &ok);
    if (fin && ok) {
      done = true;
      break;
    }
    size_t ll = strlen(line);
    if (resp && !cut && len + ll + 2 > cap) {
      size_t ncap = (len + ll + 2) * 2;
      char *grown = heap_caps_realloc_prefer(resp, ncap, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
      if (grown) {
        resp = grown;
        cap = ncap;
      } else {
        cut = true;  // whole lines only: what is kept stays parseable
        devlog("AT! no memory: reply to %.40s cut at %u bytes", cmd, (unsigned)len);
      }
    }
    if (resp && !cut) {
      if (len) resp[len++] = '\n';
      memcpy(resp + len, line, ll + 1);
      len += ll;
    }
    if (fin) {
      done = true;
      break;
    }
  }
  if (!done) devlog("AT! timeout after %d ms: %s", timeout_ms, cmd);
  busy_since_us = 0;
  if (cut && len == 0) {  // nothing kept at all: say "no reply", not an empty one
    free(resp);
    resp = NULL;
  }
  if (ok_out) *ok_out = ok;
  return resp;
}

char *modem_cmd(const char *cmd, int timeout_ms, bool *ok) {
  xSemaphoreTake(lock, portMAX_DELAY);
  char *r = cmd_locked(cmd, timeout_ms, ok);
  xSemaphoreGive(lock);
  return r;
}

static void cmd_quiet(const char *cmd, int timeout_ms) { free(cmd_locked(cmd, timeout_ms, NULL)); }

// ---------- reply parsing ----------

// Value after "PREFIX:" on the line that has it.
static void field(const char *resp, const char *prefix, char *out, size_t cap) {
  out[0] = 0;
  if (!resp) return;
  const char *p = strstr(resp, prefix);
  if (!p) return;
  p += strlen(prefix);
  while (*p == ' ') p++;
  size_t n = strcspn(p, "\n");
  if (n >= cap) n = cap - 1;
  memcpy(out, p, n);
  out[n] = 0;
}

// First line unless it is a header or an error (e.g. IMEI for AT+CGSN).
static void bare(const char *resp, char *out, size_t cap) {
  out[0] = 0;
  if (!resp || resp[0] == '+' || strstr(resp, "ERROR")) return;
  size_t n = strcspn(resp, "\n");
  if (n >= cap) n = cap - 1;
  memcpy(out, resp, n);
  out[n] = 0;
}

static void quoted(const char *v, int nth, char *out, size_t cap) {
  out[0] = 0;
  const char *p = v;
  for (int i = 0; i <= nth; i++) {
    const char *a = strchr(p, '"');
    if (!a) return;
    const char *b = strchr(a + 1, '"');
    if (!b) return;
    if (i == nth) {
      size_t n = (size_t)(b - a - 1);
      if (n >= cap) n = cap - 1;
      memcpy(out, a + 1, n);
      out[n] = 0;
      return;
    }
    p = b + 1;
  }
}

static int second_number(const char *v) {
  const char *c = strchr(v, ',');
  return c ? atoi(c + 1) : -1;
}

static char *q(const char *cmd, int t) { return cmd_locked(cmd, t, NULL); }

// Registration denied: log why, once at start and then hourly, and upload at
// once. Home network = first 5 digits of the IMSI (country and operator code,
// not personal). The network scan can take up to 3 minutes.
static int64_t last_denied_diag_us;
static void diagnose_denied_locked(void) {
  last_denied_diag_us = esp_timer_get_time();
  devlog("modem: not registered (cs %d, lte %d); collecting the reason", st.reg_cs, st.reg_eps);
  devlog("modem: SIM home network (IMSI prefix) %.5s, network in use %s", st.imsi, st.oper);
  static const char *const cmds[] = {"AT+CEER", "AT+CNMP?", "AT+CNBP?", "AT+CPOL?", "AT+CNSMOD?", "AT+CGREG?", "AT+CFUN?"};
  for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) free(q(cmds[i], 3000));
  free(q("AT+COPS=?", 180000));
  devlog("modem: denied-registration report done");
  logupload_soon();
}

static const char *reg_name(int s) {
  switch (s) {
    case 0: return "not registered";
    case 1: return "registered (home)";
    case 2: return "searching";
    case 3: return "denied";
    case 5: return "registered (roaming)";
    case 6: return "SMS only (home)";
    case 7: return "SMS only (roaming)";
    case 4: return "unknown";
    case 8: return "emergency only";
    default: return "-";
  }
}

static bool reg_ok(int s) { return s == 1 || s == 5 || s == 6 || s == 7; }

// Self-healing when the SIM is ready but the modem does not register (seen
// after a SIM was taken out and put back while powered): after 3 minutes turn
// the radio off and on; after two such tries restart the modem, at most every
// 6 hours. Alerts: mobile network lost for 3 minutes / back, SIM problem.
static int64_t unreg_since_us, last_fix_us, last_reset_us;
static int radio_cycles;
static int prev_cs = -1, prev_eps = -1;
static bool lost_posted, sim_bad_posted, sim_was_ready;
static int sim_bad_reads;

static void radio_restart_locked(void) {
  free(q("AT+CFUN=0", 15000));
  vTaskDelay(pdMS_TO_TICKS(3000));
  free(q("AT+CFUN=1", 15000));
}

static void sim_alerts(void) {
  bool ready = !strcmp(st.sim, "READY");
  if (ready) {
    if (sim_bad_posted) event_alert("SIM ready again");
    sim_bad_posted = false;
    sim_bad_reads = 0;
    sim_was_ready = true;
    return;
  }
  // Two bad readings in a row (30 s), so a modem restart does not count.
  if (sim_was_ready && !sim_bad_posted && ++sim_bad_reads >= 2) {
    sim_bad_posted = true;
    event_alert("SIM problem: %.40s. SMS cannot arrive until it is fixed", st.sim[0] ? st.sim : "no answer");
  }
}

static void recover_locked(void) {
  int64_t now = esp_timer_get_time();
  bool ok = reg_ok(st.reg_cs) || reg_ok(st.reg_eps);
  if (st.reg_cs != prev_cs || st.reg_eps != prev_eps) {
    devlog("modem: registration cs %d (%s), lte %d (%s), operator %s", st.reg_cs, reg_name(st.reg_cs), st.reg_eps,
           reg_name(st.reg_eps), st.oper[0] ? st.oper : "none");
    if (prev_cs != -1) logupload_soon();
    prev_cs = st.reg_cs;
    prev_eps = st.reg_eps;
  }
  sim_alerts();
  if (ok || strcmp(st.sim, "READY")) {
    if (ok && lost_posted) event_alert("Mobile network back (%s)", st.oper[0] ? st.oper : "registered");
    if (ok) lost_posted = false;
    unreg_since_us = 0;
    radio_cycles = 0;
    return;
  }
  if (!unreg_since_us) unreg_since_us = now;
  if (now - unreg_since_us < 180LL * 1000000) return;
  if (!lost_posted) {
    lost_posted = true;
    int s = st.reg_eps >= 0 ? st.reg_eps : st.reg_cs;
    event_alert("Mobile network lost for 3 min (%s): SMS cannot arrive until it is back", reg_name(s));
  }
  if (last_fix_us && now - last_fix_us < 300LL * 1000000) return;
  last_fix_us = now;
  if (!last_denied_diag_us || now - last_denied_diag_us > 3600LL * 1000000) diagnose_denied_locked();
  if (radio_cycles < 2) {
    radio_cycles++;
    devlog("modem: not registered for %lld s; radio off and on (try %d)", (now - unreg_since_us) / 1000000, radio_cycles);
    radio_restart_locked();
  } else if (!last_reset_us || now - last_reset_us > 6 * 3600LL * 1000000) {
    last_reset_us = now;
    radio_cycles = 0;
    event_post("Mobile network not registered for %lld min; restarting the modem", (now - unreg_since_us) / 60000000);
    reset_requested = true;
    free(q("AT+CRESET", 5000));
  }
  logupload_soon();
}

// The APN the modem uses when it attaches to LTE. LTE attach carries a data
// connection request, and a network refuses the whole registration (reported
// as "denied") when that APN is wrong for the SIM. The modem keeps context 1
// in its own memory across restarts and SIM changes, so a value left by
// earlier firmware or for another SIM (China Mobile's "cmnet" did exactly
// this) breaks registration.
//
// APN setting given: the modem must use it. Setting empty (automatic): the
// modem first tries what it has; while the network denies registration, the
// gateway tries in turn the APN that last worked for this SIM's network
// (remembered in flash), the one Android lists for it (apn_table.c), and a
// blank APN (the network picks the SIM's default), a minute each. An APN that
// registers is remembered for that network.
static char apn_tried[4][64];
static int apn_ntried;
static int64_t apn_change_us;
static bool apn_saved, apn_gave_up;

static void apn_reset(void) {
  apn_done = apn_saved = apn_gave_up = false;
  apn_ntried = 0;
  apn_change_us = 0;
}

// Returns false if the reply could not be read (no memory): `have` is then unknown,
// not empty, and nothing may be decided from it.
static bool stored_apn_locked(char *have, size_t cap) {
  have[0] = 0;
  char *r = q("AT+CGDCONT?", 3000);
  if (!r) return false;
  const char *p = strstr(r, "+CGDCONT: 1,");
  if (p) {
    char line[200];
    size_t n = strcspn(p, "\n");
    if (n >= sizeof(line)) n = sizeof(line) - 1;
    memcpy(line, p, n);
    line[n] = 0;
    quoted(line, 1, have, cap);
    // After attach the modem reports the full network name of the APN
    // ("mobile.three.com.hk.MNC003.MCC454.GPRS"); keep the part a user would type.
    for (char *s = have; *s; s++)
      if (s[0] == '.' && tolower((unsigned char)s[1]) == 'm' && tolower((unsigned char)s[2]) == 'n' &&
          tolower((unsigned char)s[3]) == 'c' && isdigit((unsigned char)s[4])) {
        *s = 0;
        break;
      }
  }
  free(r);
  return true;
}

static void set_apn_locked(const char *have, const char *apn, const char *why) {
  devlog("modem: APN \"%s\" -> \"%s\" (%s); restarting the radio", have, apn, why);
  free(q("AT+CFUN=0", 15000));
  char c[96];
  snprintf(c, sizeof(c), "AT+CGDCONT=1,\"IP\",\"%s\"", apn);
  bool ok = false;
  free(cmd_locked(c, 5000, &ok));
  if (!ok) devlog("modem: the modem refused the APN change");
  free(q("AT+CFUN=1", 15000));
  apn_change_us = esp_timer_get_time();
  logupload_soon();
}

// The remembered APN for a network; false if none is remembered.
static bool apn_memory(const char *plmn, char *out, size_t cap) {
  out[0] = 0;
  nvs_handle_t h;
  if (nvs_open("apn", NVS_READONLY, &h) != ESP_OK) return false;
  size_t len = cap;
  bool found = nvs_get_str(h, plmn, out, &len) == ESP_OK;
  if (!found) out[0] = 0;
  nvs_close(h);
  return found;
}

static void apn_remember(const char *plmn, const char *apn) {
  char old[64];
  if (apn_memory(plmn, old, sizeof(old)) && !strcmp(old, apn)) return;  // no flash write when nothing changed
  nvs_handle_t h;
  if (nvs_open("apn", NVS_READWRITE, &h) != ESP_OK) return;
  nvs_set_str(h, plmn, apn);
  nvs_commit(h);
  nvs_close(h);
  devlog("modem: remembered APN \"%s\" for network %s", apn, plmn);
}

static bool apn_was_tried(const char *a) {
  for (int i = 0; i < apn_ntried; i++)
    if (!strcmp(apn_tried[i], a)) return true;
  return false;
}

static void apn_mark_tried(const char *a) {
  if (apn_ntried < 4 && !apn_was_tried(a)) snprintf(apn_tried[apn_ntried++], sizeof(apn_tried[0]), "%s", a);
}

static void apn_step_locked(void) {
  if (strcmp(st.sim, "READY")) return;
  char want[64], have[64];
  cfg_get("apn", want, sizeof(want));
  if (strchr(want, '"')) want[0] = 0;
  if (want[0]) {
    if (apn_done) return;
    if (!stored_apn_locked(have, sizeof(have))) return;  // try again on the next check
    apn_done = true;
    if (strcmp(have, want)) set_apn_locked(have, want, "from settings");
    else devlog("modem: APN \"%s\" (from settings)", have);
    return;
  }
  if (st.imsi[0] < '0' || st.imsi[0] > '9') return;  // SIM identity not read yet
  char plmn[8];
  const char *listed = apn_table_find(st.imsi, plmn, sizeof(plmn));
  bool reg = reg_ok(st.reg_cs) || reg_ok(st.reg_eps);
  if (reg) {
    if (!apn_saved) {
      if (!stored_apn_locked(have, sizeof(have))) return;
      apn_saved = true;
      devlog("modem: registered with APN \"%s\" (network %s; Android lists \"%s\")", have, plmn, listed ? listed : "none");
      apn_remember(plmn, have);
    }
    return;
  }
  bool denied = st.reg_cs == 3 || st.reg_eps == 3;
  int64_t now = esp_timer_get_time();
  if (!denied || apn_gave_up || (apn_change_us && now - apn_change_us < 60LL * 1000000)) return;
  if (!stored_apn_locked(have, sizeof(have))) return;
  apn_mark_tried(have);
  char mem[64];
  if (!apn_memory(plmn, mem, sizeof(mem))) mem[0] = 0;
  const char *cand[3] = {mem[0] ? mem : NULL, listed, ""};
  static const char *const why[3] = {"last worked for this network", "Android's APN for this network",
                                     "blank: the network picks the default"};
  for (int i = 0; i < 3; i++) {
    if (!cand[i] || apn_was_tried(cand[i])) continue;
    apn_mark_tried(cand[i]);
    devlog("modem: registration denied with APN \"%s\" on SIM network %s", have, plmn);
    set_apn_locked(have, cand[i], why[i]);
    return;
  }
  apn_gave_up = true;
  devlog("modem: registration still denied after trying %d APNs; set the APN under Settings > Internet", apn_ntried);
  event_alert("Mobile network denies registration with every APN tried; set the SIM's APN under Settings > Internet");
}

static void read_sim_ids_locked(void);

// A status reply that could not be kept (no memory): keep the last known state and
// try again at the next check (15 s), rather than act on a reply that only looks empty
// (it would read as "not registered" and start modem recovery).
#define REPLY_OR_SKIP(r)                                              \
  do {                                                                \
    if (!(r)) {                                                       \
      devlog("modem: status check skipped (no memory for a reply)"); \
      return;                                                         \
    }                                                                 \
  } while (0)

static void refresh_locked(void) {
  char v[160];
  char *r = q("AT+CPIN?", 3000);
  REPLY_OR_SKIP(r);
  field(r, "+CPIN:", st.sim, sizeof(st.sim));
  if (!st.sim[0]) snprintf(st.sim, sizeof(st.sim), "%.31s", r);
  free(r);
  r = q("AT+CSQ", 2000);
  REPLY_OR_SKIP(r);
  field(r, "+CSQ:", v, sizeof(v));
  st.csq = v[0] ? atoi(v) : 99;
  free(r);
  r = q("AT+CREG?", 2000);
  REPLY_OR_SKIP(r);
  field(r, "+CREG:", v, sizeof(v));
  st.reg_cs = second_number(v);
  free(r);
  r = q("AT+CEREG?", 2000);
  REPLY_OR_SKIP(r);
  field(r, "+CEREG:", v, sizeof(v));
  st.reg_eps = second_number(v);
  free(r);
  r = q("AT+COPS?", 5000);
  REPLY_OR_SKIP(r);
  field(r, "+COPS:", v, sizeof(v));
  quoted(v, 0, st.oper, sizeof(st.oper));
  free(r);
  r = q("AT+CPSI?", 3000);
  REPLY_OR_SKIP(r);
  field(r, "+CPSI:", st.cpsi, sizeof(st.cpsi));
  free(r);
  r = q("AT+CPMS?", 3000);
  REPLY_OR_SKIP(r);
  field(r, "+CPMS:", st.cpms, sizeof(st.cpms));
  free(r);
  if (!strcmp(st.sim, "READY") && (!st.imsi[0] || strstr(st.imsi, "ERROR"))) read_sim_ids_locked();
  if (!st.own_number[0] && !strcmp(st.sim, "READY")) {
    r = q("AT+CNUM", 3000);
    field(r, "+CNUM:", v, sizeof(v));
    quoted(v, 1, st.own_number, sizeof(st.own_number));
    free(r);
  }
  apn_step_locked();
  st.last_refresh_us = esp_timer_get_time();
  if ((st.reg_cs == 3 || st.reg_eps == 3) && !strcmp(st.sim, "READY") &&
      (!last_denied_diag_us || st.last_refresh_us - last_denied_diag_us > 3600LL * 1000000))
    diagnose_denied_locked();
  recover_locked();
}

// Answers kept only in the log, for diagnosing later features remotely.
static const char *const PROBE_ONCE[] = {"ATI",        "AT+CGMR",   "AT+CSUB",    "AT+CNMP?",  "AT+CGDCONT?",
                                         "AT+CGATT?",  "AT+CGPADDR", "AT+CSMS?",  "AT+CSCA?",  "AT+CNMI=?",
                                         "AT+CPMS=?",  "AT+CUSBCFG?", "AT+CUSBPIDSWITCH?", "AT+CATR?", "AT+CBC",
                                         "AT+CPMUTEMP", NULL};

// IMEI sanity: 15 digits with a valid Luhn check digit. The first 8 digits
// (TAC) name the device model, so they are logged (in two groups of 4 so the
// log masking leaves them readable); the serial part stays masked.
static void check_imei(const char *imei) {
  size_t n = strlen(imei);
  bool digits = n == 15;
  for (size_t i = 0; i < n && digits; i++) digits = imei[i] >= '0' && imei[i] <= '9';
  if (!digits) {
    devlog("modem: IMEI is not 15 digits (%u chars)", (unsigned)n);
    return;
  }
  int sum = 0;
  for (int i = 0; i < 14; i++) {
    int d = imei[i] - '0';
    if (i % 2 == 1) {
      d *= 2;
      if (d > 9) d -= 9;
    }
    sum += d;
  }
  int check = (10 - sum % 10) % 10;
  devlog("modem: IMEI model code (TAC) %.4s %.4s, check digit %s", imei, imei + 4,
         check == imei[14] - '0' ? "valid" : "INVALID (IMEI altered or corrupt)");
}

// SIM identity, read again once the SIM is ready (it is not at power-on).
static void read_sim_ids_locked(void) {
  char *r = q("AT+CICCID", 2000);
  field(r, "+ICCID:", st.iccid, sizeof(st.iccid));
  free(r);
  r = q("AT+CIMI", 2000);
  bare(r, st.imsi, sizeof(st.imsi));
  free(r);
  if (st.imsi[0]) devlog("modem: SIM home network (IMSI prefix) %.5s", st.imsi);
}

// SMS: PDU mode, store on arrival and notify (+CMTI). Polling covers the case
// where notifications go to the USB port instead of the UART.
static void sms_setup_locked(void) {
  sms_setup_us = 0;
  cmd_quiet("AT+CMGF=0", 2000);
  cmd_quiet("AT+CNMI=2,1,0,0,0", 2000);
}

static void identify_locked(void) {
  char *r;
  cmd_quiet("ATE0", 2000);
  cmd_quiet("AT+CMEE=2", 2000);
  // Registration reports with the network's reject cause (mode 3), else location (2).
  bool ok3 = false;
  free(cmd_locked("AT+CEREG=3", 2000, &ok3));
  if (!ok3) cmd_quiet("AT+CEREG=2", 2000);
  cmd_quiet("AT+CREG=2", 2000);
  r = q("AT+CGMM", 2000);
  bare(r, st.model, sizeof(st.model));
  free(r);
  r = q("AT+CGMR", 2000);
  field(r, "+CGMR:", st.revision, sizeof(st.revision));
  free(r);
  r = q("AT+CGSN", 2000);
  bare(r, st.imei, sizeof(st.imei));
  free(r);
  check_imei(st.imei);
  r = q("AT+CICCID", 2000);
  field(r, "+ICCID:", st.iccid, sizeof(st.iccid));
  free(r);
  r = q("AT+CIMI", 2000);
  bare(r, st.imsi, sizeof(st.imsi));
  free(r);
  for (int i = 0; PROBE_ONCE[i]; i++) cmd_quiet(PROBE_ONCE[i], 5000);
  // PIN unlock if configured and needed.
  char pin[12];
  cfg_get("sim_pin", pin, sizeof(pin));
  r = q("AT+CPIN?", 3000);
  if (r && strstr(r, "SIM PIN") && pin[0]) {
    char c[32];
    snprintf(c, sizeof(c), "AT+CPIN=%s", pin);
    devlog("modem: SIM asks for a PIN, sending the configured one");
    uart_write_bytes(UART, c, strlen(c));
    uart_write_bytes(UART, "\r", 1);
    vTaskDelay(pdMS_TO_TICKS(3000));
  }
  free(r);
  sms_setup_locked();
  // Calls: caller number with each RING; key-press reports where the firmware
  // has the SIM800-style switch (an ERROR here is expected on firmware that
  // reports keys without it).
  cmd_quiet("AT+CLIP=1", 2000);
  cmd_quiet("AT+DDET=1", 2000);
}

// ---------- SMS ingestion ----------

typedef struct {
  int ref;
  int64_t first_seen_us;
} pending_t;
static pending_t pend[8];

static int64_t first_seen(int ref) {
  int64_t now = esp_timer_get_time();
  for (int i = 0; i < 8; i++)
    if (pend[i].ref == ref && pend[i].first_seen_us) return pend[i].first_seen_us;
  for (int i = 0; i < 8; i++)
    if (!pend[i].first_seen_us || now - pend[i].first_seen_us > 3600LL * 1000000) {
      pend[i].ref = ref;
      pend[i].first_seen_us = now;
      return now;
    }
  return now;
}

static void forget_ref(int ref) {
  for (int i = 0; i < 8; i++)
    if (pend[i].ref == ref) pend[i].first_seen_us = 0;
}

typedef struct {
  int index;
  sms_t *m;
} listed_t;

// SIM messages already saved on the board (see simseen.h), in PSRAM, kept in NVS.
static simseen_t *seen;
static bool seen_dirty;

static void seen_load(void) {
  if (seen) return;
  seen = heap_caps_calloc(1, sizeof(simseen_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!seen) return;
  nvs_handle_t h;
  size_t len = sizeof(*seen);
  if (nvs_open("sms", NVS_READONLY, &h) == ESP_OK) {
    if (nvs_get_blob(h, "simseen", seen, &len) != ESP_OK) len = 0;
    nvs_close(h);
  } else {
    len = 0;
  }
  simseen_check(seen, (unsigned)len);
}

static void seen_save(void) {
  if (!seen || !seen_dirty) return;
  nvs_handle_t h;
  if (nvs_open("sms", NVS_READWRITE, &h) != ESP_OK) return;
  if (nvs_set_blob(h, "simseen", seen, sizeof(*seen)) == ESP_OK && nvs_commit(h) == ESP_OK) seen_dirty = false;
  nvs_close(h);
}

static bool already_saved(uint32_t fp) { return seen && simseen_has(seen, fp); }

static void remember(uint32_t fp) {
  if (!seen) return;
  simseen_add(seen, fp);
  seen_dirty = true;
}

static void delete_index(int index) {
  if (!cfg_bool("sms_del")) return;
  char c[24];
  snprintf(c, sizeof(c), "AT+CMGD=%d", index);
  bool ok = false;
  free(cmd_locked(c, 5000, &ok));
  if (ok) st.sim_deleted++;
}

// Lists the SIM, stores complete messages durably, then removes them from the SIM.
static void poll_sms_locked(void) {
  cmd_quiet("AT+CMGF=0", 2000);
  seen_load();
  char *r = cmd_locked("AT+CMGL=4", 20000, NULL);
  // As many entries as the SIM listed (SIMs hold 10 to 255), so none is left behind.
  int max_list = 0;
  for (const char *q = r; q && (q = strstr(q, "+CMGL:")); q += 6) max_list++;
  listed_t *L = calloc(max_list ? max_list : 1, sizeof(listed_t));
  if (!L) {
    devlog("sms: out of memory for the SMS list");
    free(r);
    return;
  }
  int n = 0;
  const char *p = r;
  while (p && *p && n < max_list) {
    const char *e = strchr(p, '\n');
    if (!strncmp(p, "+CMGL:", 6) && e) {
      int idx = atoi(p + 6);
      const char *pdu = e + 1;
      size_t pl = strcspn(pdu, "\n");
      char *hex = strndup(pdu, pl);
      // About 1 KB each, up to 40 of them: PSRAM, not the scarce internal RAM.
      sms_t *m = heap_caps_malloc(sizeof(sms_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
      if (!m || !hex) {
        devlog("sms: out of memory reading index %d; retrying next check", idx);
        free(m);
        free(hex);
        break;
      }
      int rc = sms_pdu_decode(hex, m);
      if (rc == 0) {
        L[n].index = idx;
        L[n].m = m;
        n++;
      } else {
        devlog("sms: index %d not decodable (%s), %u hex chars; stored raw", idx, sms_pdu_error(rc),
               (unsigned)pl);
        // Keep it anyway so nothing is lost silently (once).
        uint32_t fp = simseen_fp("?", "", hex, -2, 0);
        if (already_saved(fp)) {
          st.sim_dups++;
          delete_index(idx);
        } else if (smsstore_add("?", "", hex, 1)) {
          remember(fp);
          delete_index(idx);
        }
        free(m);
      }
      free(hex);
      p = pdu + pl;
      if (*p) p++;
      continue;
    }
    p = e ? e + 1 : NULL;
  }
  free(r);

  for (int i = 0; i < n; i++) {
    sms_t *m = L[i].m;
    if (!m) continue;
    if (m->concat_ref < 0 || m->concat_total <= 1) {
      uint32_t fp = simseen_fp(m->sender, m->timestamp, m->text, -1, 0);
      if (already_saved(fp)) {  // still on the SIM from an earlier check
        st.sim_dups++;
        delete_index(L[i].index);
        continue;
      }
      uint32_t id = smsstore_add(m->sender, m->timestamp, m->text, 1);
      if (id) {
        st.stored_count++;
        remember(fp);
        delete_index(L[i].index);
      }
      continue;
    }
    // Multipart: collect parts with the same sender and reference.
    int idx[16] = {0};
    sms_t *part[16] = {0};
    int have = 0;
    for (int k = i; k < n; k++) {
      sms_t *o = L[k].m;
      if (!o || o->concat_ref != m->concat_ref || o->concat_total != m->concat_total || strcmp(o->sender, m->sender))
        continue;
      int s = o->concat_seq - 1;
      if (s >= 0 && s < 16 && !part[s]) {
        part[s] = o;
        idx[s] = L[k].index;
        have++;
      }
    }
    int total = m->concat_total > 16 ? 16 : m->concat_total;
    // Parts saved on an earlier check and still on the SIM are left out; the rest
    // (a part that came later) are saved as usual.
    uint32_t pfp[16] = {0};
    int had = have;
    for (int s = 0; s < 16; s++)
      if (part[s]) {
        pfp[s] = simseen_fp(part[s]->sender, part[s]->timestamp, part[s]->text, part[s]->concat_ref, s + 1);
        if (already_saved(pfp[s])) {
          st.sim_dups++;
          delete_index(idx[s]);
          part[s] = NULL;
          have--;
        }
      }
    bool dup = have == 0;
    if (dup) forget_ref(m->concat_ref);
    bool complete = have >= total && have == had;
    bool stale = esp_timer_get_time() - first_seen(m->concat_ref) > 10LL * 60 * 1000000;
    if (!dup && (complete || stale)) {
      size_t cap = 16 * SMS_TEXT_MAX + 32;
      char *text = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
      if (!text) break;
      text[0] = 0;
      for (int s = 0; s < total; s++) {
        if (part[s]) strncat(text, part[s]->text, cap - strlen(text) - 1);
        else strncat(text, " [missing part] ", cap - strlen(text) - 1);
      }
      uint32_t id = smsstore_add(m->sender, m->timestamp, text, total);
      free(text);
      if (id) {
        st.stored_count++;
        for (int s = 0; s < 16; s++)
          if (part[s]) remember(pfp[s]);
        for (int s = 0; s < total; s++)
          if (part[s]) delete_index(idx[s]);
        forget_ref(m->concat_ref);
      }
    }
    // Mark all parts of this message as handled for this pass.
    for (int k = i; k < n; k++)
      if (L[k].m && L[k].m->concat_ref == m->concat_ref && L[k].m->concat_total == m->concat_total &&
          !strcmp(L[k].m->sender, m->sender) && L[k].m != m) {
        free(L[k].m);
        L[k].m = NULL;
      }
  }
  for (int i = 0; i < n; i++) free(L[i].m);
  free(L);
  seen_save();
}

// ---------- task ----------

static void modem_task(void *arg) {
  gpio_reset_pin(MODEM_EN_PIN);
  gpio_set_direction(MODEM_EN_PIN, GPIO_MODE_OUTPUT);
  gpio_set_level(MODEM_EN_PIN, 1);
  uart_config_t uc = {.baud_rate = MODEM_BAUD,
                      .data_bits = UART_DATA_8_BITS,
                      .parity = UART_PARITY_DISABLE,
                      .stop_bits = UART_STOP_BITS_1,
                      .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
                      .source_clk = UART_SCLK_DEFAULT};
  uart_driver_install(UART, 8192, 2048, 0, NULL, 0);  // internal RAM is scarce
  uart_param_config(UART, &uc);
  uart_set_pin(UART, MODEM_UART_TX, MODEM_UART_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
  devlog("modem: UART1 rx=%d tx=%d %d baud, enable GPIO%d held high", MODEM_UART_RX, MODEM_UART_TX, MODEM_BAUD,
         MODEM_EN_PIN);

  int64_t t0 = esp_timer_get_time();
  bool warned = false;
  for (;;) {
    xSemaphoreTake(lock, portMAX_DELAY);
    bool ok = false;
    free(cmd_locked("AT", 1000, &ok));
    if (ok) {
      st.alive = true;
      st.boot_wait_ms = (esp_timer_get_time() - t0) / 1000;
      devlog("modem: answered AT after %lld ms", st.boot_wait_ms);
      identify_locked();
      refresh_locked();
      xSemaphoreGive(lock);
      break;
    }
    xSemaphoreGive(lock);
    int64_t waited = (esp_timer_get_time() - t0) / 1000;
    if (waited > 45000 && !warned) {
      warned = true;
      event_alert("Modem not answering on the serial port after 45 s. Check the 4G DIP switch is ON.");
    }
    vTaskDelay(pdMS_TO_TICKS(waited > 60000 ? 5000 : 1000));
  }

  int64_t next_sms = 0, next_refresh = 0;
  for (;;) {
    int64_t now = esp_timer_get_time();
    xSemaphoreTake(lock, portMAX_DELAY);
    char line[2048];
    for (int d = 0; d < 64 && read_line(line, sizeof(line), 0); d++) handle_urc(line);  // bounded: a chattering line must not hold the lock
    if (now >= next_refresh) {
      bool ok = false;
      free(cmd_locked("AT", 1500, &ok));
      if (!ok) {
        if (st.alive) event_alert("Modem stopped answering on the serial port");
        st.alive = false;
      } else {
        if (!st.alive) {
          devlog("modem: answering again");
          st.alive = true;
          identify_locked();
        }
        refresh_locked();
      }
      next_refresh = now + 15LL * 1000000;
    }
    if (st.alive && sms_setup_us && now >= sms_setup_us) {
      free(q("AT+CNMI?", 2000));  // for the log: what the refresh left
      sms_setup_locked();
    }
    if (st.alive && (sms_poll_now || now >= next_sms)) {
      sms_poll_now = false;
      poll_sms_locked();
      next_sms = now + (int64_t)cfg_int("sms_poll_s") * 1000000;
    }
    xSemaphoreGive(lock);
    vTaskDelay(pdMS_TO_TICKS(200));
  }
}

void modem_uart_start(void) {
  lock = xSemaphoreCreateMutex();
  xTaskCreatePinnedToCore(modem_task, "modem_at", 10240, NULL, 5, NULL, 1);
}

bool modem_alive(void) { return st.alive; }

// Reads exactly n raw bytes that follow a "+CFTRANTX: DATA,n" line.
static bool read_exact(uint8_t *buf, size_t n, int timeout_ms) {
  size_t got = 0;
  int64_t until = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
  while (got < n && esp_timer_get_time() < until) {
    int r = uart_read_bytes(UART, buf + got, n - got, pdMS_TO_TICKS(100));
    if (r > 0) got += (size_t)r;
  }
  return got == n;
}

// One AT+CFTRANTX exchange; data blocks are appended to out. Returns bytes
// received, or -1 if the modem answered ERROR or stalled.
static long tran_locked(const char *cmd, FILE *out, char *err, size_t errcap) {
  char line[256];
  for (int d = 0; d < 64 && read_line(line, sizeof(line), 0); d++) handle_urc(line);  // bounded: a chattering line must not hold the lock
  devlog("AT> %s", cmd);
  uart_write_bytes(UART, cmd, strlen(cmd));
  uart_write_bytes(UART, "\r", 1);
  uint8_t *buf = malloc(4096);
  if (!buf) return -1;
  long total = 0;
  int64_t idle_until = esp_timer_get_time() + 15LL * 1000000;
  for (;;) {
    if (esp_timer_get_time() > idle_until) {
      snprintf(err, errcap, "modem stopped sending the file");
      total = -1;
      break;
    }
    if (!read_line(line, sizeof(line), 100)) continue;
    if (!strcmp(line, cmd)) continue;
    if (!strncmp(line, "+CFTRANTX: DATA", 15)) {
      const char *c = strchr(line, ',');
      long n = c ? atol(c + 1) : 0;
      while (n > 0) {
        size_t k = n > 4096 ? 4096 : (size_t)n;
        if (!read_exact(buf, k, 5000)) {
          snprintf(err, errcap, "file data cut short");
          total = -1;
          break;
        }
        if (fwrite(buf, 1, k, out) != k) {
          snprintf(err, errcap, "board storage full");
          total = -1;
          break;
        }
        total += (long)k;
        n -= (long)k;
      }
      if (total < 0) break;
      idle_until = esp_timer_get_time() + 15LL * 1000000;
      continue;
    }
    if (!strncmp(line, "+CFTRANTX:", 10)) continue;  // "+CFTRANTX: 0" = end of data
    if (unsolicited(line, cmd)) {
      handle_urc(line);
      continue;
    }
    bool ok = false;
    if (is_final(line, &ok)) {
      if (!ok) {
        snprintf(err, errcap, "modem: %s", line);
        total = -1;
      }
      break;
    }
  }
  free(buf);
  return total;
}

long modem_file_read(const char *path, FILE *out, char *err, size_t errcap) {
  const long CH = 32768;
  long done = 0;
  char cmd[120];
  for (;;) {
    snprintf(cmd, sizeof(cmd), "AT+CFTRANTX=\"%s\",%ld,%ld", path, done, CH);
    xSemaphoreTake(lock, portMAX_DELAY);
    long n = tran_locked(cmd, out, err, errcap);
    if (n < 0 && done == 0) {
      // Firmware without the <location> argument: take the whole file at once.
      devlog("modem: chunked file read refused (%s), reading the whole file", err);
      err[0] = 0;
      snprintf(cmd, sizeof(cmd), "AT+CFTRANTX=\"%s\"", path);
      n = tran_locked(cmd, out, err, errcap);
      xSemaphoreGive(lock);
      return n;
    }
    xSemaphoreGive(lock);
    if (n < 0) {
      // Asking past the end of a file that is an exact multiple of the chunk.
      if (done > 0) devlog("modem: file read stopped at %ld bytes (%s)", done, err);
      return done > 0 ? done : -1;
    }
    done += n;
    if (n < CH) return done;
    vTaskDelay(pdMS_TO_TICKS(50));  // let SMS and call work in
  }
}

void modem_file_delete(const char *path) {
  // AT+FSDEL works on the current directory: change to it, delete by name.
  char cmd[120], dir[8] = "C:/";
  const char *slash = strrchr(path, '/');
  if (slash && slash - path < 7) snprintf(dir, sizeof(dir), "%.*s", (int)(slash - path + 1), path);
  bool ok;
  snprintf(cmd, sizeof(cmd), "AT+FSCD=%s", dir);
  free(modem_cmd(cmd, 3000, &ok));
  snprintf(cmd, sizeof(cmd), "AT+FSDEL=%s", slash ? slash + 1 : path);
  free(modem_cmd(cmd, 5000, &ok));
}

void modem_own_number(char *out, size_t cap) {
  xSemaphoreTake(lock, portMAX_DELAY);
  snprintf(out, cap, "%s", st.own_number);
  xSemaphoreGive(lock);
}


void modem_radio(int *csq, char *oper, size_t ocap, char *cpsi, size_t ccap) {
  if (!lock_brief()) {
    if (csq) *csq = 99;
    if (oper && ocap) oper[0] = 0;
    if (cpsi && ccap) cpsi[0] = 0;
    return;
  }
  if (csq) *csq = st.csq;
  if (oper) snprintf(oper, ocap, "%s", st.oper);
  if (cpsi) snprintf(cpsi, ccap, "%s", st.cpsi);
  xSemaphoreGive(lock);
}

void modem_brief(char *out, size_t cap) {
  if (!lock_brief()) {
    snprintf(out, cap, "modem busy");
    return;
  }
  int s = reg_ok(st.reg_eps) ? st.reg_eps : reg_ok(st.reg_cs) ? st.reg_cs : st.reg_eps;
  char sig[24] = "unknown";
  if (st.csq >= 0 && st.csq < 99) snprintf(sig, sizeof(sig), "%d dBm", -113 + 2 * st.csq);
  snprintf(out, cap, "SIM %s, %s on %s, signal %s", st.sim[0] ? st.sim : "?", reg_name(s), st.oper[0] ? st.oper : "no network",
           sig);
  xSemaphoreGive(lock);
}

void modem_status_json(cJSON *root) {
  cJSON *m = cJSON_AddObjectToObject(root, "modem");
  cJSON_AddStringToObject(m, "busy_cmd", modem_busy_ms() ? busy_cmd : "");
  cJSON_AddNumberToObject(m, "busy_ms", (double)modem_busy_ms());
  if (!lock_brief()) {
    cJSON_AddBoolToObject(m, "alive", st.alive);
    cJSON_AddBoolToObject(m, "busy", true);
    return;
  }
  cJSON_AddBoolToObject(m, "busy", false);
  cJSON_AddBoolToObject(m, "alive", st.alive);
  cJSON_AddStringToObject(m, "model", st.model);
  cJSON_AddStringToObject(m, "revision", st.revision);
  cJSON_AddStringToObject(m, "imei", st.imei);
  cJSON_AddStringToObject(m, "iccid", st.iccid);
  cJSON_AddStringToObject(m, "sim", st.sim);
  cJSON_AddStringToObject(m, "own_number", st.own_number);
  cJSON_AddStringToObject(m, "operator", st.oper);
  cJSON_AddNumberToObject(m, "csq", st.csq);
  cJSON_AddNumberToObject(m, "rssi_dbm", st.csq >= 0 && st.csq <= 31 ? -113 + 2 * st.csq : 0);
  cJSON_AddStringToObject(m, "lte_reg", reg_name(st.reg_eps));
  cJSON_AddStringToObject(m, "cs_reg", reg_name(st.reg_cs));
  cJSON_AddStringToObject(m, "radio", st.cpsi);
  cJSON_AddStringToObject(m, "sms_storage", st.cpms);
  cJSON_AddNumberToObject(m, "sms_saved_since_boot", st.stored_count);
  cJSON_AddNumberToObject(m, "sms_notifications", st.cmti_count);
  cJSON_AddNumberToObject(m, "modem_restarts", modem_boots);
  xSemaphoreGive(lock);
}

void modem_summary(char *out, size_t cap) {
  if (!lock_brief()) {
    snprintf(out, cap, "modem BUSY: \"%s\" running for %lld ms (alive %d, +CMTI %u, stored %u)\n", busy_cmd,
             modem_busy_ms(), st.alive, st.cmti_count, st.stored_count);
    return;
  }
  snprintf(out, cap,
           "modem alive: %s (first answer after %lld ms)\nmodel: %s / %s\nsim: %s, operator: %s, csq: %d\n"
           "lte reg: %d (%s), cs reg: %d (%s)\ncpsi: %s\ncpms: %s\nimei/iccid/imsi/own: %s / %s / %s / %s\n"
           "urc: %u, +CMTI: %u, stored: %u, removed from SIM: %u, already saved (skipped): %u, modem restarts: %u\n",
           st.alive ? "yes" : "no", st.boot_wait_ms, st.model, st.revision, st.sim, st.oper, st.csq, st.reg_eps,
           reg_name(st.reg_eps), st.reg_cs, reg_name(st.reg_cs), st.cpsi, st.cpms, st.imei, st.iccid, st.imsi,
           st.own_number, st.urc_count, st.cmti_count, st.stored_count, st.sim_deleted, st.sim_dups, modem_boots);
  xSemaphoreGive(lock);
}

// ---------- sending ----------

// Waits for the "> " prompt of AT+CMGS; false on ERROR or timeout.
static bool wait_prompt(int timeout_ms) {
  int64_t until = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
  char seen[64];
  size_t n = 0;
  while (esp_timer_get_time() < until) {
    uint8_t c;
    if (uart_read_bytes(UART, &c, 1, pdMS_TO_TICKS(20)) != 1) continue;
    if (c == '>') return true;
    if (n < sizeof(seen) - 1) seen[n++] = (char)c;
    seen[n] = 0;
    if (strstr(seen, "ERROR")) return false;
  }
  return false;
}

int modem_send_sms(const char *to, const char *text, char *err, size_t errcap) {
  static uint8_t ref;
  if (errcap) err[0] = 0;
  sms_submit_part_t *parts = malloc(sizeof(sms_submit_part_t) * SMS_SUBMIT_MAX_PARTS);
  if (!parts) {
    snprintf(err, errcap, "out of memory");
    return -1;
  }
  int n = sms_pdu_encode_submit(to, text, ++ref, parts, SMS_SUBMIT_MAX_PARTS);
  if (n < 0) {
    snprintf(err, errcap, n == -1 ? "invalid phone number" : n == -2 ? "message too long (max 8 parts)" : "invalid text");
    free(parts);
    return n;
  }
  xSemaphoreTake(lock, portMAX_DELAY);
  int sent = 0;
  if (!st.alive) {
    snprintf(err, errcap, "modem not answering");
    goto done;
  }
  cmd_quiet("AT+CMGF=0", 2000);
  for (int i = 0; i < n; i++) {
    char line[256], c[24];
    for (int d = 0; d < 64 && read_line(line, sizeof(line), 0); d++) handle_urc(line);  // bounded: a chattering line must not hold the lock
    snprintf(c, sizeof(c), "AT+CMGS=%d", parts[i].tpdu_len);
    devlog("AT> %s (part %d/%d)", c, i + 1, n);
    uart_write_bytes(UART, c, strlen(c));
    uart_write_bytes(UART, "\r", 1);
    if (!wait_prompt(10000)) {
      snprintf(err, errcap, "modem refused to send (no prompt) at part %d/%d", i + 1, n);
      uart_write_bytes(UART, "\x1B", 1);  // cancel
      goto done;
    }
    uart_write_bytes(UART, parts[i].hex, strlen(parts[i].hex));
    uart_write_bytes(UART, "\x1A", 1);
    bool ok = false, fin = false;
    int64_t until = esp_timer_get_time() + 60LL * 1000000;
    while (!fin && esp_timer_get_time() < until) {
      if (!read_line(line, sizeof(line), 100)) continue;
      if (looks_like_pdu(line)) continue;  // echo of the PDU
      if (unsolicited(line, "AT+CMGS")) {
        handle_urc(line);
        continue;
      }
      log_line("AT<", line);
      if (!strncmp(line, "+CMGS:", 6)) ok = true;
      else {
        bool fok = false;
        if (is_final(line, &fok)) {
          if (!fok) {
            snprintf(err, errcap, "network rejected part %d/%d: %s", i + 1, n, line);
            ok = false;
          }
          fin = true;
        }
      }
    }
    if (!ok) {
      if (!err[0]) snprintf(err, errcap, "no confirmation from the network for part %d/%d", i + 1, n);
      goto done;
    }
    sent++;
  }
done:
  xSemaphoreGive(lock);
  free(parts);
  devlog("sms: sent %d of %d part(s) to %s", sent, n, to);
  return sent == n ? n : -1;
}

bool modem_registered(void) {
  if (!lock_brief()) return false;
  bool ok = reg_ok(st.reg_cs) || reg_ok(st.reg_eps);
  xSemaphoreGive(lock);
  return ok;
}

void modem_restart(const char *why) {
  xSemaphoreTake(lock, portMAX_DELAY);
  devlog("modem: restarting the modem (%s)", why);
  reset_requested = true;
  free(q("AT+CRESET", 5000));
  xSemaphoreGive(lock);
}
