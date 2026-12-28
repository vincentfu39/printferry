// 用 UART 接印表機主機板的 TX／RX／GND。給沒有 USB 主機功能的 ESP32（原版、C3、C6）。
// 只送資料，不接重置腳，所以這塊板子重開不會影響列印。
#include "usb_link.h"
#if !CONFIG_FERRY_USB
#include <atomic>
#include <mutex>
#include "driver/uart.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace xlb {
static constexpr uart_port_t PORT = UART_NUM_1;
static Printer *s_pr;
static std::mutex s_tx;                          // 換鮑率不能插在一行中間

static void rx_task(void *) {
  char b[256];
  s_pr->connected();                             // UART 分不出有沒有插線；印表機沒回應時畫面會說明
  for (;;) { const int n = uart_read_bytes(PORT, b, sizeof b, pdMS_TO_TICKS(20)); if (n > 0) s_pr->rx(b, n); }
}
bool link_send(const char *d, size_t n) { std::lock_guard<std::mutex> l(s_tx); return uart_write_bytes(PORT, d, n) == (int)n && uart_wait_tx_done(PORT, pdMS_TO_TICKS(1000)) == ESP_OK; }
static std::atomic<int> s_rate{0}, s_want{0};
void link_baud(int baud) { std::lock_guard<std::mutex> l(s_tx); s_want = baud; if (baud != s_rate && uart_set_baudrate(PORT, baud) == ESP_OK) s_rate = baud; }
bool link_same() { return s_rate == s_want; }
bool link_start(Printer &pr, int baud) {
  s_pr = &pr; s_rate = s_want = baud;
  uart_config_t c = {}; c.baud_rate = baud; c.data_bits = UART_DATA_8_BITS; c.parity = UART_PARITY_DISABLE; c.stop_bits = UART_STOP_BITS_1; c.flow_ctrl = UART_HW_FLOWCTRL_DISABLE; c.source_clk = UART_SCLK_DEFAULT;
  return uart_driver_install(PORT, 4096, 0, 0, nullptr, 0) == ESP_OK && uart_param_config(PORT, &c) == ESP_OK &&
    uart_set_pin(PORT, CONFIG_FERRY_UART_TX, CONFIG_FERRY_UART_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE) == ESP_OK && xTaskCreate(rx_task, "uart_rx", 4096, nullptr, 9, nullptr) == pdPASS;
}
}
#endif
