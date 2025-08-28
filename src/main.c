/*
 * SIM7600 Zephyr app:
 *  - Async UART line parser (double-buffer)
 *  - AT helpers (OK/ERROR/TIMEOUT)
 *  - 3G→2G registration sequence
 *  - 30s CSQ summary (log only, no gating)
 *  - PDP attach + activate (CGATT=1, CGACT=1,1)
 *  - HTTPS POST over TLS using AT+CCH* (manual HTTP/1.1)
 *
 * Notes:
 *  - Requires devicetree nodes: uart0, modem_pwr, sim_reset.
 *  - APN set to ufone.pinternet by default (change below if needed).
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

LOG_MODULE_REGISTER(sim7600_cch_demo, LOG_LEVEL_INF);

/* ---------------- DeviceTree ---------------- */
#define UART_NODE DT_NODELABEL(uart0)
static const struct device *uart_dev = DEVICE_DT_GET(UART_NODE);

#define MODEM_PWR_NODE DT_NODELABEL(modem_pwr)
#define SIM_RESET_NODE DT_NODELABEL(sim_reset)

static const struct gpio_dt_spec modem_pwr     = GPIO_DT_SPEC_GET(MODEM_PWR_NODE, gpios);
static const struct gpio_dt_spec sim_reset_pin = GPIO_DT_SPEC_GET(SIM_RESET_NODE, gpios);

/* ---------------- Config ---------------- */
#define APN_DEFAULT   "ufone.pinternet" /* change if needed */
#define USE_RTS_CTS   0                 /* set 1 if RTS/CTS are wired */

#define SERVER        "v1.toaviate.com"
#define PORT          "443"
#define API_PATH      "/api/v1/fox/settings"

/* extra custom headers; each line MUST end with \r\n */
#define EXTRA_HDRS \
  "Api-Key: eW91a25vd25vdGhpbmdqb25zbm93\r\n" \
  "Authorization: Basic aGVyZWJlOmRyYWdvbnM=\r\n" \
  "Origin: foxAvionix11\r\n" \
  "Referer: foxAvionix\r\n"

/* TLS channel/context id (0..9) */
#define SSL_CTX_ID 0

/* ---------------- UART buffers & state ---------------- */
#define RX_BUF_SIZE      512
#define MAX_LINE_SIZE    1024
#define LAST_RESP_MAX    8192  /* big enough to hold CCHRECV payload chunk */

static uint8_t rx_buf1[RX_BUF_SIZE];
static uint8_t rx_buf2[RX_BUF_SIZE];
static char    line_buf[MAX_LINE_SIZE];
static size_t  line_pos = 0;

/* rolling store of last modem response block (newline-delimited) */
static char    last_response[LAST_RESP_MAX];

/* prompt flags */
static volatile bool got_prompt_gt = false;        /* '>' prompt (e.g. CCHSEND) */
static volatile bool got_prompt_download = false;  /* "DOWNLOAD" for HTTPDATA */

/* TX pacing gate */
static struct k_sem tx_done_sem;

/* ---------------- Small helpers ---------------- */
#ifndef HAVE_MEMMEM
static void *memmem_fallback(const void *h, size_t hlen, const void *n, size_t nlen)
{
    if (!h || !n || !nlen || hlen < nlen) return NULL;
    const uint8_t *H = (const uint8_t *)h;
    const uint8_t *N = (const uint8_t *)n;
    for (size_t i = 0; i + nlen <= hlen; ++i) {
        if (H[i] == N[0] && memcmp(&H[i], N, nlen) == 0) return (void *)&H[i];
    }
    return NULL;
}
#define memmem memmem_fallback
#endif

static void store_last_modem_line(const char *line)
{
    size_t cur = strlen(last_response);
    size_t add = strlen(line) + 1; /* + '\n' */
    if (cur + add + 1 >= sizeof(last_response)) {
        last_response[0] = '\0';
        cur = 0;
    }
    strncat(last_response, line, sizeof(last_response) - cur - 2);
    strcat(last_response, "\n");
}

static bool wait_gt_prompt(int timeout_ms)
{
    int waited = 0;
    while (waited < timeout_ms) {
        if (got_prompt_gt) { got_prompt_gt = false; return true; }
        k_msleep(10);
        waited += 10;
    }
    return false;
}

/* ---------------- UART async callback ---------------- */
static void uart_cb(const struct device *dev, struct uart_event *evt, void *user_data)
{
    ARG_UNUSED(dev); ARG_UNUSED(user_data);

    switch (evt->type) {
    case UART_RX_RDY: {
        const uint8_t *p = &evt->data.rx.buf[evt->data.rx.offset];
        size_t n = evt->data.rx.len;
        for (size_t i = 0; i < n; i++) {
            char c = (char)p[i];

            if (c == '>') {
                got_prompt_gt = true;
                LOG_INF("Modem: >");
                line_pos = 0;
                continue;
            }
            if (c == '\r') continue;

            if (c == '\n') {
                line_buf[line_pos] = '\0';
                if (line_pos > 0 && strncmp(line_buf, "AT", 2) != 0) {
                    LOG_INF("Modem: %s", line_buf);
                    store_last_modem_line(line_buf);
                    if (strstr(line_buf, "DOWNLOAD")) got_prompt_download = true;
                }
                line_pos = 0;
            } else if (line_pos < (MAX_LINE_SIZE - 1)) {
                line_buf[line_pos++] = c;
            } else {
                line_pos = 0; /* overflow guard */
            }
        }
        break;
    }
    case UART_TX_DONE:
    case UART_TX_ABORTED:
        k_sem_give(&tx_done_sem);
        break;

    case UART_RX_BUF_REQUEST:
        uart_rx_buf_rsp(uart_dev, rx_buf2, sizeof(rx_buf2));
        break;

    case UART_RX_DISABLED:
        uart_rx_enable(uart_dev, rx_buf1, sizeof(rx_buf1), 200);
        break;

    default:
        break;
    }
}

/* ---------------- TX helpers ---------------- */
static void send_raw_blocking(const uint8_t *buf, size_t len)
{
    const size_t CHUNK = 256;
    size_t off = 0;
    while (off < len) {
        size_t n = (len - off > CHUNK) ? CHUNK : (len - off);
        (void)uart_tx(uart_dev, buf + off, n, SYS_FOREVER_MS);
        (void)k_sem_take(&tx_done_sem, K_SECONDS(5));
        off += n;
    }
}

static void send_bytes_paced(const char *buf, size_t len)
{
    const size_t CHUNK = 64;
    size_t i = 0;
    while (i < len) {
        size_t n = (len - i > CHUNK) ? CHUNK : (len - i);
        (void)uart_tx(uart_dev, (const uint8_t *)&buf[i], n, SYS_FOREVER_MS);
        i += n;
        k_msleep(2);
    }
}

static void send_line(const char *s)
{
    char tmp[128];
    size_t n = snprintk(tmp, sizeof(tmp), "%s\r\n", s);
    send_bytes_paced(tmp, n);
}

/* ---------------- AT helpers ---------------- */
typedef enum { CMD_OK = 0, CMD_ERROR, CMD_TIMEOUT } cmd_res_t;

static cmd_res_t send_at_cmd_wait_rc(const char *cmd, const char *expected, int timeout_ms)
{
    last_response[0] = '\0';
    if (cmd) {
        LOG_INF("Sending: %s", cmd);
        send_line(cmd);
    }

    int waited = 0;
    while (waited < timeout_ms) {
        k_msleep(50);
        waited += 50;

        if (strstr(last_response, "ERROR")) return CMD_ERROR;
        if (expected && strstr(last_response, expected)) return CMD_OK;

        /* stop early once final OK appears */
        if (strstr(last_response, "\nOK") || strstr(last_response, "OK\n")) {
            if (!expected) return CMD_OK;
            return strstr(last_response, expected) ? CMD_OK : CMD_ERROR;
        }
    }

    LOG_WRN("Timeout waiting for '%s' (%d ms)", expected ? expected : "OK", timeout_ms);
    return CMD_TIMEOUT;
}

static bool send_at_cmd_with_retry(const char *cmd, const char *expect,
                                   int timeout_ms, int retries, int delay_ms)
{
    for (int i = 1; i <= retries; ++i) {
        LOG_INF("Attempt %d: %s", i, cmd);
        cmd_res_t r = send_at_cmd_wait_rc(cmd, expect, timeout_ms);
        if (r == CMD_OK) return true;
        LOG_WRN("  -> %s; retry in %d ms", (r == CMD_TIMEOUT ? "TIMEOUT" : "ERROR"), delay_ms);
        k_msleep(delay_ms);
    }
    return false;
}

static bool at_probe(void)
{
    for (int i = 0; i < 5; ++i) {
        if (send_at_cmd_wait_rc("AT", "OK", 1200) == CMD_OK) return true;
        k_msleep(200);
    }
    return false;
}

/* ---------------- Noise control / flow ---------------- */
static void quiet_sms_urcs(void)
{
    (void)send_at_cmd_with_retry("AT+CNMI=2,0,0,0,0","OK",3000,2,200);
    (void)send_at_cmd_with_retry("AT+CPMS=\"ME\",\"ME\",\"ME\"","OK",3000,2,200);
}

static void set_flow_control(bool rtscts)
{
    (void)send_at_cmd_with_retry(rtscts ? "AT+IFC=2,2" : "AT+IFC=0,0", "OK", 5000, 2, 200);
}

/* ---------------- Power/reset ---------------- */
static void modem_power_on(void)
{
    if (!device_is_ready(modem_pwr.port)) {
        LOG_ERR("Modem power GPIO not ready");
        return;
    }
    gpio_pin_configure_dt(&modem_pwr, GPIO_OUTPUT_INACTIVE);
    gpio_pin_set_dt(&modem_pwr, 0);
    k_msleep(1500);
    gpio_pin_set_dt(&modem_pwr, 1);
    LOG_INF("Modem power pin HIGH (start pulse)");
    k_msleep(300);
}

static void sim_reset_init_pin(void)
{
    if (!device_is_ready(sim_reset_pin.port)) {
        LOG_WRN("SIM reset GPIO not ready");
        return;
    }
    gpio_pin_configure_dt(&sim_reset_pin, GPIO_OUTPUT_INACTIVE);
    gpio_pin_set_dt(&sim_reset_pin, 0);
    LOG_INF("SIM reset pin low");
}

/* ---------------- Reg helpers ---------------- */
static bool wait_cpin_ready(int ms)
{
    int waited = 0;
    while (waited < ms) {
        cmd_res_t r = send_at_cmd_wait_rc("AT+CPIN?", "READY", 2000);
        if (r == CMD_OK) return true;
        k_msleep(500);
        waited += 2500;
    }
    return false;
}

static bool wait_reg_2g3g(int ms)
{
    LOG_INF("Wait 2G/3G registration up to %d ms", ms);
    int waited = 0;
    while (waited < ms) {
        if (send_at_cmd_wait_rc("AT+CREG?",  "+CREG: 0,1", 3000) == CMD_OK) return true;
        if (send_at_cmd_wait_rc("AT+CREG?",  "+CREG: 0,5", 3000) == CMD_OK) return true;
        if (send_at_cmd_wait_rc("AT+CGREG?", "+CGREG: 0,1", 3000) == CMD_OK) return true;
        if (send_at_cmd_wait_rc("AT+CGREG?", "+CGREG: 0,5", 3000) == CMD_OK) return true;
        k_msleep(2000); waited += 2000;
    }
    return false;
}

static bool try_rat_sequence(void)
{
    /* RF on; URCs verbose for EPS (harmless on 2G/3G) */
    (void)send_at_cmd_with_retry("AT+CFUN=1", "OK", 5000, 3, 300);
    (void)send_at_cmd_with_retry("AT+CEREG=2","OK", 3000, 2, 200);

    LOG_INF("Trying WCDMA (3G)...");
    if (send_at_cmd_with_retry("AT+CNMP=14", "OK", 10000, 3, 300) &&
        wait_reg_2g3g(120000)) {
        LOG_INF("Registered on 3G.");
        return true;
    }

    LOG_WRN("3G didn’t register; trying GSM (2G)...");
    if (send_at_cmd_with_retry("AT+CNMP=13", "OK", 10000, 3, 300) &&
        wait_reg_2g3g(120000)) {
        LOG_INF("Registered on 2G.");
        return true;
    }

    LOG_ERR("RAT sequence failed (3G→2G).");
    return false;
}

/* ---------------- APN, attach, activate ---------------- */
static void set_apn_cgdcont(const char *apn)
{
    char cmd[96];
    if (!apn || !*apn) apn = APN_DEFAULT;
    snprintk(cmd, sizeof(cmd), "AT+CGDCONT=1,\"IP\",\"%s\"", apn);
    (void)send_at_cmd_with_retry(cmd, "OK", 15000, 3, 300);
}

static bool ensure_pdp_up(void)
{
    if (!send_at_cmd_with_retry("AT+CGATT=1", "OK", 20000, 5, 800)) return false;
    if (!send_at_cmd_with_retry("AT+CGACT=1,1", "OK", 30000, 5, 800)) return false;
    return true;
}

/* ---------------- CSQ summary (30s log only) ---------------- */
static int csq_quanta_to_dbm(int q)
{
    if (q < 0 || q > 31) return INT32_MIN;
    return -113 + 2*q;
}
static const char *csq_bucket(int q)
{
    if (q == 99) return "unknown";
    if (q <= 7)  return "bad";
    if (q <= 11) return "fair";
    if (q <= 15) return "good";
    if (q <= 19) return "very good";
    return "excellent";
}
static void csq_log_summary(int ms_total)
{
    int best_q = -1, valid = 0, total = 0;
    int elapsed = 0;
    while (elapsed < ms_total) {
        if (send_at_cmd_wait_rc("AT+CSQ", "+CSQ:", 2000) == CMD_OK) {
            int q = 99, ber = 99;
            /* last_response contains a line "+CSQ: q,ber" */
            const char *p = strstr(last_response, "+CSQ:");
            if (p) (void)sscanf(p, "+CSQ: %d,%d", &q, &ber);
            if (q != 99 && q >= 0 && q <= 31) { valid++; if (q > best_q) best_q = q; }
            total++;
        }
        k_msleep(2000);
        elapsed += 2000;
    }
    int dbm = csq_quanta_to_dbm(best_q);
    LOG_INF("Signal summary after %d ms: %s; best CSQ=%d (%s%d dBm), %d/%d valid samples",
            ms_total,
            (best_q < 0 ? "unknown" : csq_bucket(best_q)),
            (best_q < 0 ? 99 : best_q),
            (dbm == INT32_MIN ? "~" : "~"),
            (dbm == INT32_MIN ? 0 : dbm),
            valid, total);
}

/* ---------------- Minimal HTTP over CCH (TLS) ---------------- */
static bool parse_http_headers_nl(const char *buf, size_t len,
                                  int *out_status, int *out_content_len,
                                  size_t *out_hdr_end, bool *out_chunked)
{
    if (out_status)      *out_status = -1;
    if (out_content_len) *out_content_len = -1;
    if (out_hdr_end)     *out_hdr_end = 0;
    if (out_chunked)     *out_chunked = false;

    /* our UART callback normalizes CRLF to '\n'; header/body sep becomes "\n\n" */
    const char *sep = NULL;
    for (size_t i = 0; i + 1 < len; ++i) {
        if (buf[i] == '\n' && buf[i+1] == '\n') { sep = &buf[i+2]; break; }
    }
    if (!sep) return false;

    if (out_hdr_end) *out_hdr_end = (size_t)(sep - buf);

    /* status line */
    const char *st = strstr(buf, "HTTP/1.1 ");
    if (st && out_status) {
        int code = 0; (void)sscanf(st + 9, "%d", &code);
        *out_status = code;
    }

    /* headers */
    const char *p = buf;
    while (p < sep) {
        const char *e = memchr(p, '\n', (size_t)(sep - p));
        if (!e) e = sep;
        if (e - p >= 15 && !memcmp(p, "Content-Length:", 15)) {
            int clen = -1;
            (void)sscanf(p + 15, " %d", &clen);
            if (out_content_len) *out_content_len = clen;
        } else if (e - p >= 18 && !memcmp(p, "Transfer-Encoding:", 18)) {
            if (memmem(p, (size_t)(e - p), "chunked", 7) && out_chunked) *out_chunked = true;
        }
        p = e + (e < sep ? 1 : 0);
    }
    return true;
}

static bool sim7600_cch_https_post(const char *host, const char *port,
                                   const char *path,
                                   const char *json_body,
                                   const char *extra_headers,
                                   int *out_status,
                                   char *out_body, size_t *inout_body_cap)
{
    if (!host || !port || !path || !json_body) return false;

    char cmd[256];

    /* start TLS service; verification disabled by default (CCHSSLCFG=0,0) */
    if (!send_at_cmd_with_retry("AT+CCHSET=0", "OK", 5000, 3, 300)) return false;
    if (!send_at_cmd_with_retry("AT+CCHSTART","OK", 60000, 5, 500)) goto stop_fail;
    if (!send_at_cmd_with_retry("AT+CCHSSLCFG=0,0","OK", 20000, 3, 300)) goto stop_fail;

    /* open TLS socket */
    snprintk(cmd, sizeof(cmd), "AT+CCHOPEN=%d,\"%s\",%s,2", SSL_CTX_ID, host, port);
    if (!send_at_cmd_with_retry(cmd, "OK", 60000, 3, 1000)) goto stop_fail;
    {
        char expect[32];
        snprintk(expect, sizeof(expect), "+CCHOPEN: %d,0", SSL_CTX_ID);
        if (send_at_cmd_wait_rc(NULL, expect, 120000) != CMD_OK) goto close_fail;
    }

    /* build HTTP/1.1 POST */
    char http[1024];
    const int blen = (int)strlen(json_body);
    int hlen = snprintk(
        http, sizeof(http),
        "POST %s HTTP/1.1\r\n"
        "Host: %s\r\n"
        "%s"
        "Connection: close\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: %d\r\n"
        "\r\n"
        "%s",
        path, host, extra_headers ? extra_headers : "", blen, json_body
    );
    if (hlen <= 0 || hlen >= (int)sizeof(http)) goto close_fail;

    /* send */
    snprintk(cmd, sizeof(cmd), "AT+CCHSEND=%d,%d", SSL_CTX_ID, hlen);
    send_line(cmd); /* expect '>' */
    if (!wait_gt_prompt(60000)) { LOG_ERR("No '>' for CCHSEND"); goto close_fail; }
    send_bytes_paced(http, (size_t)hlen);

    /* receive */
    static char rx[8192];
    size_t rx_used = 0;
    bool headers_done = false, chunked = false, peer_closed = false;
    size_t hdr_end = 0;
    int status = -1, content_len = -1;

    uint64_t deadline = k_uptime_get() + 120000;

    while (k_uptime_get() < deadline) {
        if (send_at_cmd_wait_rc(NULL, "+CCHRECV:", 15000) == CMD_OK) {
            int ch=-1, announced=-1;
            (void)sscanf(last_response, "+CCHRECV: %d,%d", &ch, &announced);
            if (announced > 0) {
                snprintk(cmd, sizeof(cmd), "AT+CCHRECV=%d,%d", SSL_CTX_ID, announced);
                if (send_at_cmd_wait_rc(cmd, "+CCHRECV:", 30000) == CMD_OK) {
                    /* last_response = "+CCHRECV: x,n\n<payload...>\nOK\n" (CR stripped) */
                    char *first_nl = strchr(last_response, '\n');
                    if (first_nl) {
                        char *payload = first_nl + 1;
                        char *ok = strstr(payload, "\nOK");
                        size_t got = ok ? (size_t)(ok - payload) : strlen(payload);
                        if (got) {
                            size_t room = sizeof(rx) - rx_used;
                            if (got > room) got = room;
                            memcpy(rx + rx_used, payload, got);
                            rx_used += got;
                        }
                    }
                }
            }

            if (!headers_done) {
                headers_done = parse_http_headers_nl(rx, rx_used, &status, &content_len, &hdr_end, &chunked);
            }

            if (headers_done) {
                if (content_len >= 0) {
                    size_t have = (rx_used > hdr_end) ? (rx_used - hdr_end) : 0;
                    if (have >= (size_t)content_len) break;
                } else if (chunked) {
                    if (memmem(rx + hdr_end, rx_used - hdr_end, "\n0\n\n", 4)) break; /* end of chunks (NL-normalized) */
                }
            }
            continue;
        }

        if (send_at_cmd_wait_rc(NULL, "+CCH_PEER_CLOSED:", 1) == CMD_OK) {
            peer_closed = true;
            if (headers_done) break;
        }

        k_msleep(100);
    }

    /* close channel & stop TLS */
    (void)send_at_cmd_wait_rc("AT+CCHCLOSE=0","OK",5000);
    (void)send_at_cmd_wait_rc("AT+CCHSTOP",   "OK",5000);

    if (out_status) *out_status = status;

    if (out_body && inout_body_cap && *inout_body_cap) {
        size_t body_have = (rx_used > hdr_end) ? (rx_used - hdr_end) : 0;
        size_t to_copy = (body_have < (*inout_body_cap - 1)) ? body_have : (*inout_body_cap - 1);
        memcpy(out_body, rx + hdr_end, to_copy);
        out_body[to_copy] = '\0';
        *inout_body_cap = to_copy;
    }

    bool ok2xx = (status >= 200 && status < 300);
    LOG_INF("HTTPS POST (CCH) %s (HTTP %d)", ok2xx ? "OK" : "FAIL", status);
    return ok2xx || (status < 0 && peer_closed && rx_used > 0);

close_fail:
    (void)send_at_cmd_wait_rc("AT+CCHCLOSE=0","OK",3000);
stop_fail:
    (void)send_at_cmd_wait_rc("AT+CCHSTOP",   "OK",3000);
    if (out_status) *out_status = -1;
    return false;
}

/* ---------------- Bring-up one shot ---------------- */
static bool bringup_radio_and_pdp(const char *apn)
{
    if (!at_probe()) return false;

    (void)send_at_cmd_with_retry("ATE0",     "OK", 2000, 2, 100);
    (void)send_at_cmd_with_retry("AT+CMEE=2","OK", 2000, 2, 100);
    quiet_sms_urcs();
#if USE_RTS_CTS
    set_flow_control(true);
#else
    set_flow_control(false);
#endif

    LOG_INF("Waiting for SIM CPIN...");
    if (!wait_cpin_ready(45000)) return false;

    set_apn_cgdcont(apn);
    if (!try_rat_sequence()) return false;

    /* 30s signal snapshot (log only) */
    csq_log_summary(30000);

    if (!ensure_pdp_up()) return false;

    return true;
}

/* ---------------- main ---------------- */
void main(void)
{
    LOG_INF("SIM7600 CCH HTTPS demo starting...");

    if (!device_is_ready(uart_dev)) {
        LOG_ERR("UART device not ready");
        return;
    }
    uart_callback_set(uart_dev, uart_cb, NULL);
    k_sem_init(&tx_done_sem, 0, 1);
    uart_rx_enable(uart_dev, rx_buf1, sizeof(rx_buf1), 200);

    modem_power_on();
    sim_reset_init_pin();

    LOG_INF("Give modem ~15 s to boot...");
    k_sleep(K_SECONDS(15));

    if (!bringup_radio_and_pdp(APN_DEFAULT)) {
        LOG_ERR("Bring-up failed. Check SIM/APN/antenna/power.");
        return;
    }

    /* ---- HTTPS POST via CCH ---- */
    const char *json = "{\"test\":\"hello\"}";
    int status = -1;
    char body_buf[1024];
    size_t cap = sizeof(body_buf);

    bool ok = sim7600_cch_https_post(SERVER, PORT, API_PATH,
                                     json,
                                     EXTRA_HDRS,
                                     &status,
                                     body_buf, &cap);

    LOG_INF("POST done: %s (HTTP %d)", ok ? "OK" : "FAIL", status);
    if (ok && cap > 0) {
        LOG_INF("Response (trunc %zu): %s", cap, body_buf);
    }

    /* Idle loop (poll CSQ occasionally, or do your app work) */
    while (1) {
        k_sleep(K_SECONDS(30));
    }
}

/* ---- overlay hint (example) ----

/ {
    modem_pwr: modem_pwr {
        gpios = <&gpio0 10 GPIO_ACTIVE_HIGH>;
        status = "okay";
    };
    sim_reset: sim_reset {
        gpios = <&gpio0 11 GPIO_ACTIVE_HIGH>;
        status = "okay";
    };
};

&uart0 {
    current-speed = <115200>;
    status = "okay";
};

*/
