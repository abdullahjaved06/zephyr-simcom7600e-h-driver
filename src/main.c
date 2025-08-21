/*
 * SIM7600 supervisor demo for Zephyr (dual HTTPS implementations)
 * - Async UART line parser
 * - AT helpers with TIMEOUT/ERROR distinction
 * - Bring-up pipeline (RAT select, attach, PDP)
 * - Two HTTPS POST options:
 *      1) AT+CCH*  (TLS socket; manual HTTP)
 *      2) AT+HTTP* (built-in HTTP stack)
 * - Recovery ladder: teardown -> CFUN cycle -> AT+CRESET -> HW power-cycle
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

LOG_MODULE_REGISTER(sim7600_basic, LOG_LEVEL_INF);

/* ===================== Config ===================== */
/* UART wired to SIM7600 (devicetree label) */
#define UART_NODE DT_NODELABEL(uart0)
static const struct device *uart_dev = DEVICE_DT_GET(UART_NODE);

/* GPIOs (from your overlay nodes) */
#define MODEM_PWR_NODE DT_NODELABEL(modem_pwr)
static const struct gpio_dt_spec modem_pwr = GPIO_DT_SPEC_GET(MODEM_PWR_NODE, gpios);

#define SIM_RESET_NODE DT_NODELABEL(sim_reset)
static const struct gpio_dt_spec sim_reset_pin = GPIO_DT_SPEC_GET(SIM_RESET_NODE, gpios);

/* Networking / API */
#define SERVER      "v1.toaviate.com"
#define PORT        "443"
#define API_PATH    "/api/v1/fox/settings"
#define APN_1NCE    "iot.1nce.net"
#define APN_UFONE "ufone.pinternet"
#define SSL_CTX_ID  0

/* Extra headers you want on both paths (each line must end with \r\n) */
#define EXTRA_HDRS  \
    "Api-Key: eW91a25vd25vdGhpbmdqb25zbm93\r\n" \
    "Authorization: Basic aGVyZWJlOmRyYWdvbnM=\r\n" \
    "Origin: foxAvionix11\r\n" \
    "Referer: foxAvionix\r\n"

/* Choose default HTTPS implementation */
typedef enum { HTTPS_VIA_CCH = 0, HTTPS_VIA_HTTPAPI = 1 } https_impl_t;
#define HTTP_IMPL_DEFAULT HTTPS_VIA_CCH  /* change to HTTPS_VIA_CCH if you prefer */

/* Flow control: set to 1 only if RTS/CTS are physically wired */
#define USE_RTS_CTS 0

/* Globals (volatile if touched in ISR) */
static volatile bool got_prompt_gt = false;
static volatile bool got_prompt_download = false;

/* UART buffers */
#define RX_BUF_SIZE    512
#define MAX_LINE_SIZE  1024

static uint8_t rx_buf1[RX_BUF_SIZE];
static uint8_t rx_buf2[RX_BUF_SIZE];
static char line_buf[MAX_LINE_SIZE];
static size_t line_pos = 0;
static char last_response[MAX_LINE_SIZE];

/* ---------- Bring-up / recovery states ---------- */
typedef enum {
    ST_BOOT = 0,
    ST_SYNC_AT,
    ST_SIM_READY,
    ST_CONFIG_APN,
    ST_REGISTER,
    ST_PDP_UP,
    ST_ONLINE_TEST,
    ST_DO_HTTP,
    ST_IDLE,
    ST_RECOVER
} modem_state_t;

/* Recovery escalation ladder */
typedef enum {
    RV_NONE = 0,      /* just close CCH and PDP */
    RV_CFUN,          /* CFUN=0/1 */
    RV_SW_RESET,      /* AT+CRESET */
    RV_HW_POWER       /* power cycle pin */
} recover_level_t;

static recover_level_t g_recover = RV_NONE;

/* A slightly richer AT result so we can tell TIMEOUT vs ERROR */
typedef enum { CMD_OK = 0, CMD_ERROR, CMD_TIMEOUT } cmd_res_t;

/* ====== small memmem fallback (toolchains that lack it) ====== */
#ifndef HAVE_MEMMEM
static void *memmem_fallback(const void *h, size_t hlen, const void *n, size_t nlen) {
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

/* Forward decls */
static bool wait_reg_lte(int ms);
static bool wait_reg_2g3g(int ms);
static bool try_rat_sequence(void);

/* =============== Helpers: response store =============== */
static void store_last_modem_response(const char *line)
{
    size_t cur = strlen(last_response);
    size_t add = strlen(line);
    if (cur + add + 2 >= MAX_LINE_SIZE) {
        last_response[0] = '\0';
        cur = 0;
    }
    strncat(last_response, line, MAX_LINE_SIZE - cur - 2);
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

/* =============== UART callback (async, double buffer) =============== */
static void uart_cb(const struct device *dev, struct uart_event *evt, void *user_data)
{
    ARG_UNUSED(dev);
    ARG_UNUSED(user_data);

    switch (evt->type) {
     case UART_RX_RDY: {
        const uint8_t *p = &evt->data.rx.buf[evt->data.rx.offset];
        size_t n = evt->data.rx.len;
        for (size_t i = 0; i < n; i++) {
            char c = (char)p[i];

            /* PROMPT: single '>' char has no CR/LF */
            if (c == '>') {
                got_prompt_gt = true;
                LOG_INF("Modem: >");
                /* do NOT 'continue'; also store it in last_response if you want */
                /* Optionally: flush partial line buffer */
                line_pos = 0;
                continue;
            }

            /* Keep building the current line for everything else */
            if (c == '\r') continue;

            if (c == '\n') {
                line_buf[line_pos] = '\0';
                if (line_pos > 0 && strncmp(line_buf, "AT", 2) != 0) {
                    LOG_INF("Modem: %s", line_buf);
                    store_last_modem_response(line_buf);

                    /* PROMPT: detect HTTPDATA 'DOWNLOAD' which *is* newline-terminated */
                    if (strstr(line_buf, "DOWNLOAD")) {
                        got_prompt_download = true;
                    }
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

/* =============== TX pacing (Arduino-ish) =============== */
static void send_bytes_paced(const char *buf, size_t len)
{
    const size_t CHUNK = 64; /* tune if needed */
    size_t i = 0;
    while (i < len) {
        size_t n = (len - i > CHUNK) ? CHUNK : (len - i);
        (void)uart_tx(uart_dev, (const uint8_t *)&buf[i], n, SYS_FOREVER_MS);
        i += n;
        k_sleep(K_MSEC(2)); /* small gap to let modem drain FIFO */
    }
}

static void send_line(const char *s)
{
    char tmp[96];
    size_t n = snprintk(tmp, sizeof(tmp), "%s\r\n", s);
    send_bytes_paced(tmp, n);
}

/* =============== AT helpers with rich result =============== */
static cmd_res_t send_at_cmd_wait_rc(const char *cmd, const char *expected_response, int timeout_ms)
{
    last_response[0] = '\0';
    if (cmd) {
        LOG_INF("Sending: %s", cmd);
        send_line(cmd);
    }

    int waited = 0;
    while (waited < timeout_ms) {
        k_sleep(K_MSEC(50));
        waited += 50;

        if (strstr(last_response, "ERROR")) {
            return CMD_ERROR;
        }
        if (expected_response && strstr(last_response, expected_response)) {
            return CMD_OK;
        }
        /* stop early once final OK appears */
        if (strstr(last_response, "\nOK") || strstr(last_response, "OK\n")) {
            return expected_response ? (strstr(last_response, expected_response) ? CMD_OK : CMD_ERROR) : CMD_OK;
        }
    }

    LOG_WRN("Timeout: No matching response for '%s' after %d ms", cmd ? cmd : "(wait only)", timeout_ms);
    return CMD_TIMEOUT;
}

static bool send_at_cmd_with_retry(const char *cmd, const char *expected_response,
                                   int timeout_ms, int retries, int delay_ms)
{
    for (int attempt = 1; attempt <= retries; attempt++) {
        LOG_INF("Attempt %d: Sending: %s", attempt, cmd);
        cmd_res_t r = send_at_cmd_wait_rc(cmd, expected_response, timeout_ms);
        if (r == CMD_OK) {
            LOG_INF("Success after %d attempt(s)", attempt);
            return true;
        }
        LOG_WRN("Attempt %d failed (%s). Retrying in %d ms...",
                attempt, (r == CMD_TIMEOUT ? "TIMEOUT" : "ERROR"), delay_ms);
        k_msleep(delay_ms);
    }
    LOG_ERR("All %d attempts failed for command: %s", retries, cmd);
    return false;
}

static void send_at_cmd_nowait(const char *cmd)
{
    LOG_INF("Sending (no wait): %s", cmd);
    send_line(cmd);
}

static bool at_probe(void)
{
    for (int i = 0; i < 3; ++i) {
        if (send_at_cmd_wait_rc("AT", "OK", 1500) == CMD_OK) return true;
        k_msleep(200);
    }
    return false;
}

/* =============== Small helpers =============== */
static void quiet_sms_urcs(void)
{
    (void)send_at_cmd_with_retry("AT+CNMI=2,0,0,0,0","OK",3000,2,200);
    (void)send_at_cmd_with_retry("AT+CPMS=\"ME\",\"ME\",\"ME\"","OK",3000,2,200);
    /* Optional purge:
     * (void)send_at_cmd_with_retry("AT+CMGD=1,4","OK",20000,1,200);
     */
}

static void set_flow_control(bool rtscts)
{
    (void)send_at_cmd_with_retry(rtscts ? "AT+IFC=2,2" : "AT+IFC=0,0", "OK", 5000, 2, 200);
}

/* =============== GPIO / power control =============== */
static void modem_power_on(void)
{
    if (!device_is_ready(modem_pwr.port)) {
        LOG_ERR("Modem power GPIO not ready");
        return;
    }
    gpio_pin_configure_dt(&modem_pwr, GPIO_OUTPUT_INACTIVE);
    /* Your board: drive low first, then HIGH pulse starts modem */
    gpio_pin_set_dt(&modem_pwr, 0);
    k_msleep(2000);
    gpio_pin_set_dt(&modem_pwr, 1);
    LOG_INF("Modem power pin HIGH (start pulse)");
    k_sleep(K_MSEC(300));
}

static void sim_reset_init_pin(void)
{
    if (!device_is_ready(sim_reset_pin.port)) {
        LOG_ERR("SIM Reset GPIO not ready");
        return;
    }
    gpio_pin_configure_dt(&sim_reset_pin, GPIO_OUTPUT_INACTIVE);
    gpio_pin_set_dt(&sim_reset_pin, 0);
    LOG_INF("SIM Reset pin Low");
    k_sleep(K_MSEC(100));
}

/* =============== Recovery helpers =============== */
static void teardown_data(void)
{
    (void)send_at_cmd_wait_rc("AT+CCHCLOSE=0", "OK", 1500);
    (void)send_at_cmd_wait_rc("AT+CCHSTOP",    "OK", 2000);
    (void)send_at_cmd_wait_rc("AT+HTTPTERM",   "OK", 1000);
    (void)send_at_cmd_wait_rc("AT+CGACT=0,1",  "OK", 8000);
    (void)send_at_cmd_wait_rc("AT+CGATT=0",    "OK", 8000);
}

static bool cfun_cycle(void)
{
    if (!at_probe()) return false;
    if (send_at_cmd_wait_rc("AT+CFUN=0", "OK", 7000) != CMD_OK) return false;
    k_sleep(K_SECONDS(2));
    return (send_at_cmd_wait_rc("AT+CFUN=1", "OK", 15000) == CMD_OK);
}

static void sw_reset(void)
{
    (void)send_at_cmd_wait_rc("AT+CRESET", NULL, 1000); /* may not reply 'OK' */
}

static void hw_power_cycle(void)
{
    LOG_WRN("HW power-cycle...");
    if (!device_is_ready(modem_pwr.port)) return;
    gpio_pin_configure_dt(&modem_pwr, GPIO_OUTPUT_ACTIVE);
    gpio_pin_set_dt(&modem_pwr, 0);
    k_msleep(2000);
    gpio_pin_set_dt(&modem_pwr, 1);
    k_msleep(300);
    k_sleep(K_SECONDS(15));
}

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

static void recover_escalate_and_apply(void)
{
    switch (g_recover) {
    case RV_NONE:
        LOG_WRN("RECOVER: tear down data only");
        teardown_data();
        g_recover = RV_CFUN;
        break;
    case RV_CFUN:
        LOG_WRN("RECOVER: CFUN=0/1 cycle");
        teardown_data();
        if (!cfun_cycle()) {
            LOG_WRN("CFUN cycle failed");
        }
        g_recover = RV_SW_RESET;
        break;
    case RV_SW_RESET:
        LOG_WRN("RECOVER: AT+CRESET");
        sw_reset();
        k_sleep(K_SECONDS(2));
        (void)wait_cpin_ready(30000);
        g_recover = RV_HW_POWER;
        break;
    case RV_HW_POWER:
    default:
        LOG_WRN("RECOVER: hardware power cycle");
        hw_power_cycle();
        (void)wait_cpin_ready(30000);
        g_recover = RV_NONE; /* wrap */
        break;
    }
}

static void backoff_sleep(uint32_t attempt)
{
    uint32_t ms = 1000u * (attempt < 30 ? attempt : 30); /* cap at 30s */
    LOG_INF("Backoff %u ms", ms);
    k_msleep(ms);
}

/* =============== RAT & registration helpers =============== */
static bool wait_reg_lte(int ms)
{
    LOG_INF("Waiting up to %d ms for LTE (EPS) registration...", ms);
    int waited = 0;
    while (waited < ms) {
        if (send_at_cmd_wait_rc("AT+CEREG?", "+CEREG: 0,1", 3000) == CMD_OK) { LOG_INF("LTE registered (home)."); return true; }
        if (send_at_cmd_wait_rc("AT+CEREG?", "+CEREG: 0,5", 3000) == CMD_OK) { LOG_INF("LTE registered (roam)."); return true; }
        LOG_INF("LTE not registered yet; waiting...");
        k_sleep(K_MSEC(7000)); waited += 7000;
    }
    LOG_WRN("LTE registration timed out after %d ms", ms);
    return false;
}

static bool wait_reg_2g3g(int ms)
{
    LOG_INF("Waiting up to %d ms for 2G/3G registration...", ms);
    int waited = 0;
    while (waited < ms) {
        if (send_at_cmd_wait_rc("AT+CREG?",  "+CREG: 0,1", 3000) == CMD_OK) { LOG_INF("2G/3G reg (home via CREG)."); return true; }
        if (send_at_cmd_wait_rc("AT+CREG?",  "+CREG: 0,5", 3000) == CMD_OK) { LOG_INF("2G/3G reg (roam via CREG)."); return true; }
        if (send_at_cmd_wait_rc("AT+CGREG?", "+CGREG: 0,1", 3000) == CMD_OK) { LOG_INF("2G/3G reg (home via CGREG)."); return true; }
        if (send_at_cmd_wait_rc("AT+CGREG?", "+CGREG: 0,5", 3000) == CMD_OK) { LOG_INF("2G/3G reg (roam via CGREG)."); return true; }
        LOG_INF("2G/3G not registered yet; waiting...");
        k_sleep(K_MSEC(7000)); waited += 7000;
    }
    LOG_WRN("2G/3G registration timed out after %d ms", ms);
    return false;
}

static bool try_rat_sequence(void)
{
    LOG_INF("Bringing radio to full functionality (CFUN=1) and auto operator (COPS=0)...");
    (void)send_at_cmd_with_retry("AT+CFUN=1", "OK", 5000, 3, 500);
    (void)send_at_cmd_with_retry("AT+COPS=0", "OK", 10000, 3, 1000);
    LOG_INF("Enabling extended LTE URCs (CEREG=2)...");
    (void)send_at_cmd_with_retry("AT+CEREG=2", "OK", 2000, 3, 500);

    // LOG_INF("Trying LTE network...");
    // if (send_at_cmd_with_retry("AT+CNMP=38", "OK", 10000, 3, 500) && wait_reg_lte(120000)) { LOG_INF("LTE selected and registered."); return true; }
    // LOG_WRN("LTE registration failed; falling back to 3G...");

    LOG_INF("Trying 3G network...");
    if (send_at_cmd_with_retry("AT+CNMP=14", "OK", 10000, 3, 500) && wait_reg_2g3g(120000)) {
        LOG_INF("3G selected and registered.");
        return true;
    }
    LOG_WRN("3G registration failed; falling back to 2G...");

    LOG_INF("Trying 2G network...");
    if (send_at_cmd_with_retry("AT+CNMP=13", "OK", 10000, 3, 500) && wait_reg_2g3g(120000)) {
        LOG_INF("2G selected and registered.");
        return true;
    }

    LOG_ERR("All RAT attempts failed (LTE, 3G, 2G).");
    return false;
}

/* ============================================================= */
/* ================== HTTPS via AT+CCH* (RAW TLS) =============== */
/* ============================================================= */
static bool send_https_post_cch(const char *host, const char *path,
                                const char *json_body, const char *extra_headers)
{
    char cmd[192];

    quiet_sms_urcs();

    /* TLS context + channel start */
    if (!send_at_cmd_with_retry("AT+CCHSET=0", "OK", 5000, 3, 500)) return false;
    if (!send_at_cmd_with_retry("AT+CCHSTART","OK",120000,10,5000)) return false;
    if (!send_at_cmd_with_retry("AT+CCHSSLCFG=0,0","OK",120000,10,5000)) return false;

    /* Open TLS channel; URC confirms result */
    if (send_at_cmd_with_retry("AT+CCHOPEN=0,\"" SERVER "\"," PORT ",2", "OK", 120000,5,5000) != CMD_OK) return false;
    if (send_at_cmd_wait_rc(NULL, "+CCHOPEN: 0,0", 120000) != CMD_OK) return false;

    /* Build HTTP/1.1 request */
    char http[768];
    int http_len = snprintk(
        http, sizeof(http),
        "POST %s HTTP/1.1\r\n"
        "Host: %s\r\n"
        "%s" /* extra headers (already CRLF terminated) */
        "Connection: close\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: %d\r\n"
        "\r\n"
        "%s",
        path, host, (extra_headers ? extra_headers : ""), (int)strlen(json_body), json_body
    );
    if (http_len <= 0 || http_len >= (int)sizeof(http)) {
        LOG_ERR("HTTP buffer too small");
        goto close_fail;
    }

    /* Send length, wait for prompt '>' */
    // snprintk(cmd, sizeof(cmd), "AT+CCHSEND=%d,%d", SSL_CTX_ID, http_len);
    // if (send_at_cmd_wait_rc(cmd, ">", 60000) != CMD_OK) {
    //     LOG_ERR("No '>' prompt for CCHSEND");
    //     goto close_fail;
    // }
snprintk(cmd, sizeof(cmd), "AT+CCHSEND=%d,%d", SSL_CTX_ID, http_len);
send_at_cmd_nowait(cmd);
if (!wait_gt_prompt(60000)) {
    LOG_ERR("No '>' prompt for CCHSEND");
    goto close_fail;
}

    /* Send request payload */
    send_bytes_paced(http, http_len);

    /* === Receive side (URC-driven) === */
    static char rx[4096];
    size_t rx_used = 0;
    bool peer_closed = false;
    bool have_headers = false;
    int content_len = -1;
    size_t header_end_off = 0;

    uint64_t deadline = k_uptime_get() + 120000; /* overall 120s */

    while (k_uptime_get() < deadline) {
        /* Wait for data indication */
        if (send_at_cmd_wait_rc(NULL, "+CCHRECV:", 15000) == CMD_OK) {
            /* +CCHRECV: ch,n   (we fetch n bytes) */
            int ch = -1, announced = -1;
            (void)sscanf(last_response, "+CCHRECV: %d,%d", &ch, &announced);
            if (announced <= 0) continue;

            snprintk(cmd, sizeof(cmd), "AT+CCHRECV=%d,%d", SSL_CTX_ID, announced);
            if (send_at_cmd_wait_rc(cmd, "+CCHRECV:", 20000) != CMD_OK) {
                LOG_WRN("CCHRECV fetch failed");
                continue;
            }

            /* last_response: "+CCHRECV: 0,<len>\r\n<DATA...>\r\nOK" */
            char *hdr = strstr(last_response, "\r\n");
            if (!hdr) continue;
            char *payload = hdr + 2;
            char *tail_ok = strstr(payload, "\r\nOK");
            size_t got = tail_ok ? (size_t)(tail_ok - payload) : strlen(payload);

            if (got) {
                size_t room = sizeof(rx) - rx_used;
                if (got > room) got = room;           /* truncate if needed */
                memcpy(rx + rx_used, payload, got);
                rx_used += got;
            }

            if (!have_headers) {
                char *sep = memmem(rx, rx_used, "\r\n\r\n", 4);
                if (sep) {
                    have_headers = true;
                    header_end_off = (sep + 4) - rx;
                    char *cl = memmem(rx, header_end_off, "Content-Length:", 15);
                    if (cl) {
                        int len = -1;
                        char *eol = memchr(cl, '\n', (rx + header_end_off) - cl);
                        if (!eol) eol = rx + header_end_off;
                        char tmp[64] = {0};
                        size_t slice = ((size_t)(eol - cl) < sizeof(tmp)-1) ? (size_t)(eol - cl) : (sizeof(tmp)-1);
                        memcpy(tmp, cl, slice);
                        if (sscanf(tmp, "Content-Length: %d", &len) == 1 && len >= 0) content_len = len;
                    }
                }
            }

            if (have_headers && content_len >= 0) {
                size_t body_have = (rx_used > header_end_off) ? (rx_used - header_end_off) : 0;
                if (body_have >= (size_t)content_len) break; /* done */
            }
            continue;
        }

        /* Peer closed? */
        if (send_at_cmd_wait_rc(NULL, "+CCH_PEER_CLOSED:", 1) == CMD_OK) {
            peer_closed = true;
            break;
        }

        k_msleep(100);
    }

    /* Close channel */
    (void)send_at_cmd_wait_rc("AT+CCHCLOSE=0", "OK", 5000);
    (void)send_at_cmd_wait_rc("AT+CCHSTOP",    "OK", 5000);

    /* Evaluate HTTP status */
    if (rx_used == 0 && !peer_closed) {
        LOG_WRN("No data received");
        return false;
    }

    char *status = (char *)memmem(rx, rx_used, "HTTP/1.1 ", 9);
    bool ok2xx = false;
    if (status && (status + 12) <= (rx + rx_used)) {
        int code = 0;
        sscanf(status + 9, "%d", &code);
        ok2xx = (code >= 200 && code < 300);
    } else {
        LOG_WRN("No HTTP status line seen");
    }

    LOG_INF("HTTPS POST (CCH) result: %s", ok2xx ? "OK (2xx)" : "FAIL");
    return ok2xx;

close_fail:
    (void)send_at_cmd_wait_rc("AT+CCHCLOSE=0", "OK", 3000);
    (void)send_at_cmd_wait_rc("AT+CCHSTOP",    "OK", 3000);
    return false;
}

/* ============================================================= */
/* ================== HTTPS via AT+HTTP* (HTTP API) ============= */
/* ============================================================= */
static bool send_https_post_httpapi(const char *full_url,
                                    const char *json_body,
                                    const char *extra_headers)
{
    /* Housekeeping */
    (void)send_at_cmd_with_retry("ATE0", "OK", 2000, 2, 100);
    (void)send_at_cmd_with_retry("AT+CMEE=2", "OK", 2000, 2, 100);
    quiet_sms_urcs();

    /* Fresh HTTP session */
    (void)send_at_cmd_wait_rc("AT+HTTPTERM", "OK", 1000);
    if (!send_at_cmd_with_retry("AT+HTTPINIT", "OK", 20000, 5, 5000)) goto term_fail;

    /* Bind PDP CID=1 (common default) */
    // if (!send_at_cmd_with_retry("AT+HTTPPARA=\"CID\",1", "OK", 20000, 7, 5000)) goto term_fail;

    /* HTTPS on */
    if (!send_at_cmd_with_retry("AT+HTTPSSL=1", "OK", 20000, 7, 5000)) goto term_fail;

    /* URL */
    char url_cmd[256];
    snprintk(url_cmd, sizeof(url_cmd), "AT+HTTPPARA=\"URL\",\"%s\"", full_url);
    if (!send_at_cmd_with_retry(url_cmd, "OK", 20000, 7, 5000)) goto term_fail;

    /* Content-Type */
    if (!send_at_cmd_with_retry("AT+HTTPPARA=\"CONTENT\",\"application/json\"", "OK", 5000, 5, 200)) goto term_fail;

    /* Add custom headers */
    if (extra_headers && *extra_headers) {
        char hdr_cmd[512];
        snprintk(hdr_cmd, sizeof(hdr_cmd), "AT+HTTPPARA=\"USERDATA\",\"%s\"", extra_headers);
        if (!send_at_cmd_with_retry(hdr_cmd, "OK", 20000, 5, 300)) goto term_fail;
    }

    /* Optional HTTP timeout */
    (void)send_at_cmd_with_retry("AT+HTTPPARA=\"TIMEOUT\",60", "OK", 3000, 1, 100);

    /* Upload body */
    int body_len = (int)strlen(json_body);
    char data_cmd[48];
    snprintk(data_cmd, sizeof(data_cmd), "AT+HTTPDATA=%d,60000", body_len);
    if (send_at_cmd_wait_rc(data_cmd, "DOWNLOAD", 10000) != CMD_OK) goto term_fail;

    /* send body then wait for OK */
    send_bytes_paced(json_body, (size_t)body_len);
    if (send_at_cmd_wait_rc(NULL, "OK", 65000) != CMD_OK) goto term_fail;

    /* POST */
    if (!send_at_cmd_with_retry("AT+HTTPACTION=1", "OK", 2000, 1, 0)) goto term_fail;
    if (send_at_cmd_wait_rc(NULL, "+HTTPACTION:", 120000) != CMD_OK) goto term_fail;

    int meth=-1, code=-1, rlen=0;
    {
        const char *p = strstr(last_response, "+HTTPACTION:");
        if (!p || (sscanf(p, "+HTTPACTION: %d,%d,%d", &meth, &code, &rlen) != 3)) goto term_fail;
    }

    /* Read body (optional) */
    if (rlen > 0) {
        if (send_at_cmd_wait_rc("AT+HTTPREAD", "+HTTPREAD:", 10000) == CMD_OK) {
            /* just log first chunk (module also returns bytes then OK) */
            LOG_INF("HTTPREAD done");
        }
    }

    (void)send_at_cmd_wait_rc("AT+HTTPTERM", "OK", 3000);

    LOG_INF("HTTPS POST (HTTPAPI) result: %s", (code >= 200 && code < 300) ? "OK (2xx)" : "FAIL");
    return (code >= 200 && code < 300);

term_fail:
    (void)send_at_cmd_wait_rc("AT+HTTPTERM", "OK", 3000);
    return false;
}

/* ============================================================= */
/* ================= Bring-up & call selected path ============== */
/* ============================================================= */
static bool bringup_once(void)
{
    if (!send_at_cmd_with_retry("ATE0", "OK", 2000, 3, 200)) return false;
    if (!send_at_cmd_with_retry("AT+CMEE=2", "OK", 2000, 3, 200)) return false;
#if USE_RTS_CTS
    set_flow_control(true);
#else
    set_flow_control(false);
#endif

    if (!at_probe()) return false;

    if (!send_at_cmd_with_retry("AT+CFUN=1", "OK", 5000, 3, 500)) return false;
    k_sleep(K_SECONDS(2));

    if (!send_at_cmd_with_retry("AT+CPIN?", "READY", 4000, 3, 500)) return false;

    char apn_cmd[64];
    snprintk(apn_cmd, sizeof(apn_cmd), "AT+CGDCONT=1,\"IP\",\"%s\"", APN_1NCE);
    if (!send_at_cmd_with_retry(apn_cmd, "OK", 30000, 10, 500)); //return false;

    (void)send_at_cmd_with_retry("AT+COPS?", "OK", 3000, 5, 500);
    (void)send_at_cmd_with_retry("AT+CSQ", "+CSQ:", 3000, 5, 500);
    (void)send_at_cmd_with_retry("AT+CEREG=2", "OK", 3000, 5, 500);
    (void)send_at_cmd_with_retry("AT+CNMP?", "OK", 3000, 5, 500);

    if (!try_rat_sequence()) return false;

    (void)send_at_cmd_with_retry("AT+CSQ", "+CSQ:", 3000, 5, 500);

    if (!send_at_cmd_with_retry("AT+CGATT=1", "OK", 15000, 10, 3000)) return false;
    if (!send_at_cmd_with_retry("AT+CGACT=1,1", "OK", 15000, 10, 3000)) return false;

    (void)send_at_cmd_with_retry("AT+CGPADDR=1", "+CGPADDR:", 3000, 5, 3000);
    k_msleep(1000);

    /* Quick ping (optional) */
    (void)send_at_cmd_with_retry("AT+CPING=\"8.8.8.8\",1,2", "OK", 30000, 2, 2000);
    (void)send_at_cmd_wait_rc("AT+CPINGSTOP", "OK", 3000);

    return true;
}

static bool do_https_post_select(https_impl_t which)
{
    const char *json = "{\"test\":\"hello\"}";

    if (which == HTTPS_VIA_CCH) {
        return send_https_post_cch(SERVER, API_PATH, json, EXTRA_HDRS);
    } else {
        char url[256];
        snprintk(url, sizeof(url), "https://%s:%s%s", SERVER, PORT, API_PATH);
        return send_https_post_httpapi(url, json, EXTRA_HDRS);
    }
}

static bool bringup_once_and_post(void)
{
    if (!bringup_once()) return false;
    return do_https_post_select(HTTP_IMPL_DEFAULT);
}

/* ===================== Main (supervisor loop) ===================== */
void main(void)
{
    LOG_INF("SIM7600 Zephyr init starting...");

    if (!device_is_ready(uart_dev)) {
        LOG_ERR("UART device not ready");
        return;
    }

    /* Async UART setup */
    uart_callback_set(uart_dev, uart_cb, NULL);
    uart_rx_enable(uart_dev, rx_buf1, sizeof(rx_buf1), 200);

    /* Power up modem */
    modem_power_on();
    sim_reset_init_pin();

    LOG_INF("Waiting 15s for modem to boot...");
    k_sleep(K_SECONDS(15));

    modem_state_t st = ST_BOOT;
    uint32_t attempt = 0;

    for (;;) {
        switch (st) {
        case ST_BOOT:
            if (!wait_cpin_ready(45000)) {
                st = ST_RECOVER;
                break;
            }
            st = ST_SYNC_AT;
            break;

        case ST_SYNC_AT:
            if (!at_probe()) { st = ST_RECOVER; break; }
            st = ST_SIM_READY;
            break;

        case ST_SIM_READY:
            if (send_at_cmd_wait_rc("AT+CPIN?", "READY", 3000) != CMD_OK) { st = ST_RECOVER; break; }
            st = ST_CONFIG_APN;
            break;

        case ST_CONFIG_APN:
        case ST_REGISTER:
        case ST_PDP_UP:
        case ST_ONLINE_TEST:
        case ST_DO_HTTP:
        {
            bool ok = bringup_once_and_post();
            if (ok) {
                attempt = 0;
                g_recover = RV_NONE;
                st = ST_IDLE;
            } else {
                st = ST_RECOVER;
            }
            break;
        }

        case ST_IDLE:
            LOG_INF("Idle/periodic...");
            k_sleep(K_SECONDS(30));
            /* For demo: do another post; in real life do your real tasks */
            st = ST_DO_HTTP;
            break;

        case ST_RECOVER:
            attempt++;
            LOG_WRN("Entering recovery (attempt %u)", attempt);
            recover_escalate_and_apply();
            backoff_sleep(attempt);
            st = ST_BOOT;
            break;

        default:
            st = ST_RECOVER;
            break;
        }
    }
}
