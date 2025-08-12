#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>
#include <string.h>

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

/* Network / HTTP demo bits */
#define SERVER      "test.toaviate.com"
#define PORT        "443"
#define API_PATH    "/api/v1/fox/settings"
#define APN_UFONE   "ufone.pinternet"
#define SSL_CTX_ID  0

/* UART buffers */
#define RX_BUF_SIZE    512
#define MAX_LINE_SIZE  1024

static uint8_t rx_buf1[RX_BUF_SIZE];
static uint8_t rx_buf2[RX_BUF_SIZE];
static char line_buf[MAX_LINE_SIZE];
static size_t line_pos = 0;
static char last_response[MAX_LINE_SIZE];


 bool sim_ping(void);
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
            if (c == '\r') continue;

            if (c == '\n') {
                line_buf[line_pos] = '\0';
                if (line_pos > 0 && strncmp(line_buf, "AT", 2) != 0) {
                    LOG_INF("Modem: %s", line_buf);
                    store_last_modem_response(line_buf);
                }
                line_pos = 0;
            } else if (line_pos < (MAX_LINE_SIZE - 1)) {
                line_buf[line_pos++] = c;
            } else {
                /* overflow protection: reset the line */
                line_pos = 0;
            }
        }
        break; }

    case UART_RX_BUF_REQUEST:
        uart_rx_buf_rsp(uart_dev, rx_buf2, sizeof(rx_buf2));
        break;

    case UART_RX_BUF_RELEASED:
        /* nothing to do */
        break;

    case UART_RX_DISABLED:
        uart_rx_enable(uart_dev, rx_buf1, sizeof(rx_buf1), 200);
        break;

    default:
        break;
    }
}

/* =============== TX pacing (avoid overruns without flow control) =============== */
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

/* =============== AT send/wait helpers =============== */
static bool send_at_cmd_wait(const char *cmd, const char *expected_response, int timeout_ms)
{
    last_response[0] = '\0';
    LOG_INF("Sending: %s", cmd);
    send_line(cmd);

    int waited = 0;
    while (waited < timeout_ms) {
        k_sleep(K_MSEC(50));
        waited += 50;

        if (strstr(last_response, "ERROR")) {
            return false;
        }
        if (expected_response && strstr(last_response, expected_response)) {
            return true;
        }
        /* stop early once final OK appears */
        if (strstr(last_response, "\nOK") || strstr(last_response, "OK\n")) {
            return expected_response ? (strstr(last_response, expected_response) != NULL) : true;
        }
    }

    LOG_WRN("Timeout: No matching response for '%s' after %d ms", cmd, timeout_ms);
    return false;
}

static void send_at_cmd_nowait(const char *cmd)
{
    LOG_INF("Sending (no wait): %s", cmd);
    send_line(cmd);
}

static bool send_at_cmd_with_retry(const char *cmd, const char *expected_response,
                                   int timeout_ms, int retries, int delay_ms)
{
    for (int attempt = 1; attempt <= retries; attempt++) {
        LOG_INF("Attempt %d: Sending: %s", attempt, cmd);
        if (send_at_cmd_wait(cmd, expected_response, timeout_ms)) {
            LOG_INF("Success after %d attempt(s)", attempt);
            return true;
        }
        LOG_WRN("Attempt %d failed. Retrying in %d ms...", attempt, delay_ms);
        k_msleep(delay_ms);
    }
    LOG_ERR("All %d attempts failed for command: %s", retries, cmd);
    return false;
}

/* =============== GPIO control =============== */
static void modem_power_on(void)
{
    if (!device_is_ready(modem_pwr.port)) {
        LOG_ERR("Modem power GPIO not ready");
        return;
    }
    gpio_pin_configure_dt(&modem_pwr, GPIO_OUTPUT_INACTIVE);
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

/* =============== HTTPS POST demo via SIMCom CCH* (optional) =============== */
static void send_https_post(void)
{
    char cmd[160];

    // (void)send_at_cmd_wait("AT+CGATT=1", "OK", 15000);
    // (void)send_at_cmd_wait("AT+CGACT=1,1", "OK", 15000);

    (void)send_at_cmd_wait("AT+CCHSET=0", "OK", 2000);
    k_msleep(2000);
    (void)send_at_cmd_wait("AT+CCHSTART", "OK", 5000);
    k_msleep(2000);
    snprintk(cmd, sizeof(cmd), "AT+CCHSSLCFG=%d,0", SSL_CTX_ID);
    k_msleep(2000);
    (void)send_at_cmd_wait(cmd, "OK", 2000);
    k_msleep(2000);
    snprintk(cmd, sizeof(cmd), "AT+CCHOPEN=%d,\"%s\",%s,2", SSL_CTX_ID, SERVER, PORT);
    if (!send_at_cmd_wait(cmd, "+CCHOPEN: 0,0", 15000)) {
        LOG_ERR("Failed to open SSL connection");
        return;
    }
    k_msleep(2000);

    const char *post_body = "{\"test\":\"hello\"}";
    char http_request[512];
    snprintk(http_request, sizeof(http_request),
             "POST %s HTTP/1.1\r\n"
             "Host: %s\r\n"
             "Content-Type: application/json\r\n"
             "Content-Length: %d\r\n"
             "\r\n"
             "%s",
             API_PATH, SERVER, (int)strlen(post_body), post_body);

    snprintk(cmd, sizeof(cmd), "AT+CCHSEND=%d,%d", SSL_CTX_ID, (int)strlen(http_request));
    if (send_at_cmd_wait(cmd, ">", 5000)) {
        send_bytes_paced(http_request, strlen(http_request));
        LOG_INF("HTTPS POST sent.");
    } else {
        LOG_ERR("CCHSEND failed");
    }
    k_msleep(2000);

    (void)send_at_cmd_wait("AT+CCHCLOSE=0", "OK", 3000);
    k_msleep(2000);

    (void)send_at_cmd_wait("AT+CCHSTOP", "OK", 3000);
    k_msleep(2000);

}

/* ===================== Main ===================== */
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

    /* --- Early AT hygiene (no flow control path) --- */
    send_at_cmd_with_retry("ATE0", "OK", 2000, 3, 200);
    send_at_cmd_with_retry("AT+CMEE=2", "OK", 2000, 3, 200);
    send_at_cmd_with_retry("AT+IFC=0,0", "OK", 5000, 3, 500); /* no flow control */
    // Optional: slow baud if needed, then update your UART speed to match
    // send_at_cmd_with_retry("AT+IPR=57600", "OK", 2000, 3, 200);

    /* Get basic attention */
    send_at_cmd_with_retry("AT", "OK", 2000, 3, 500);

    /* Full functionality */
    send_at_cmd_with_retry("AT+CFUN=1", "OK", 5000, 3, 500);
    k_sleep(K_SECONDS(2));

    /* SIM ready? */
    if (!send_at_cmd_with_retry("AT+CPIN?", "READY", 4000, 3, 500)) {
        LOG_ERR("SIM not ready");
        return;
    }

    /* Set APN */
    char apn_cmd[64];
    snprintk(apn_cmd, sizeof(apn_cmd), "AT+CGDCONT=1,\"IP\",\"%s\"", APN_UFONE);
    if (!send_at_cmd_with_retry(apn_cmd, "OK", 5000, 3, 500)) {
        LOG_ERR("CGDCONT failed");
        return;
    }

    /* Wait for LTE registration (EPS) */
    LOG_INF("Waiting for LTE registration (CEREG)...");
    bool registered = false;
    for (int i = 0; i < 300; i++) {
        if (send_at_cmd_wait("AT+CEREG?", "+CEREG: 0,1", 3000) ||
            send_at_cmd_wait("AT+CEREG?", "+CEREG: 0,5", 3000)) {
            registered = true;
            LOG_INF("Modem is registered to network.");
            break;
        }
        k_sleep(K_MSEC(10000));
    }
    if (!registered) {
        LOG_ERR("Modem not registered to network.");
        return;
    }

    /* Diagnostics */
    (void)send_at_cmd_with_retry("AT+CSQ", "+CSQ:", 3000, 5, 500);

    /* Attach + activate PDP */
    if (!send_at_cmd_with_retry("AT+CGATT=1", "OK", 15000, 5, 3000)) {
        LOG_ERR("CGATT failed");
        return;
    }
    if (!send_at_cmd_with_retry("AT+CGACT=1,1", "OK", 15000, 5, 3000)) {
        LOG_ERR("CGACT failed");
        return;
    }

	send_at_cmd_with_retry("AT+CGPADDR=1", "+CGPADDR:", 3000, 5, 3000);
    k_msleep(5000);
    // bool ret_Val = sim_ping();
    // if(ret_Val)
    // {
    //     LOG_INF("ping success");
    // }

    // Optional: send HTTPS POST using CCH* API
send_at_cmd_with_retry("AT+CPING=\"8.8.8.8\",1,2", "OK", 30000, 20, 5000);
k_msleep(3000);
    send_at_cmd_with_retry("AT+COPS?", "OK", 3000, 3, 1000);
    k_msleep(5000);
    send_at_cmd_wait("AT+CPINGSTOP","OK",5000);
    // send_https_post();

    send_at_cmd_with_retry("AT+CCHSET=1,1", "OK", 3000, 3, 3000);
    k_msleep(1000);
    send_at_cmd_with_retry("AT+CCHSTART","OK",120000,3,3000);


    while (1) {
        k_sleep(K_SECONDS(30));
    // send_https_post();

        // (optional) background pings/URC checks
        // send_at_cmd_nowait("AT+CEREG?");
        // send_at_cmd_nowait("AT+CSQ");
    }
}

 bool sim_ping(void) {
    if (!send_at_cmd_with_retry("AT+CPING=\"8.8.8.8\",1,2", "+CPING: 1", 30000, 1, 0)) {
        /* try again once more after a short pause */
        k_msleep(5000);
        if (!send_at_cmd_with_retry("AT+CPING=\"8.8.8.8\",1,2", "+CPING: 1", 30000, 1, 0)) {
            send_at_cmd_with_retry("AT+CPINGSTOP", "OK", 5000, 1, 0);
            return false;
        }
    }
    send_at_cmd_with_retry("AT+CPINGSTOP", "OK", 5000, 1, 0);
    return true;
}
