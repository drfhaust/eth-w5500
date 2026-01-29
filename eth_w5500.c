/**
 * @file eth_w5500.c
 * @brief W5500 Ethernet driver implementation (pure ESP-IDF)
 *
 * @author Olaifa Oluwadara Daniel
 * @license MIT
 */

#include "eth_w5500.h"
#include "esp_eth.h"
#include "esp_eth_mac.h"
#include "esp_eth_phy.h"
#include "esp_eth_netif_glue.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "lwip/dns.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>

static const char *TAG = "eth_w5500";

/* ============================================================================
 * Internal State
 * ========================================================================== */

static esp_eth_handle_t s_eth_handle = NULL;
static esp_netif_t *s_eth_netif = NULL;
static esp_eth_netif_glue_handle_t s_glue_handle = NULL;
static eth_w5500_status_t s_status = ETH_W5500_STATUS_STOPPED;
static bool s_link_up = false;
static bool s_got_ip = false;
static bool s_spi_bus_initialized = false;
static int s_spi_host_used = -1;
static char s_hostname[32] = "esp32-w5500";

static eth_w5500_callback_t s_callback = NULL;
static void *s_callback_ctx = NULL;

// Store config for recovery
static eth_w5500_config_t s_config;

static esp_event_handler_instance_t s_eth_event_instance = NULL;
static esp_event_handler_instance_t s_ip_event_instance = NULL;

/* ============================================================================
 * Internal Helpers
 * ========================================================================== */

static void notify_status_change(eth_w5500_status_t new_status)
{
    if (s_callback && s_status != new_status) {
        s_callback(new_status, s_callback_ctx);
    }
    s_status = new_status;
}

static void eth_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    switch (event_id) {
        case ETHERNET_EVENT_CONNECTED:
            s_link_up = true;
            ESP_LOGI(TAG, "Link up");
            notify_status_change(ETH_W5500_STATUS_LINK_UP);
            break;

        case ETHERNET_EVENT_DISCONNECTED:
            s_link_up = false;
            s_got_ip = false;
            ESP_LOGW(TAG, "Link down");
            notify_status_change(ETH_W5500_STATUS_STARTED);
            break;

        case ETHERNET_EVENT_START:
            ESP_LOGI(TAG, "Started");
            notify_status_change(ETH_W5500_STATUS_STARTED);
            break;

        case ETHERNET_EVENT_STOP:
            s_link_up = false;
            s_got_ip = false;
            ESP_LOGI(TAG, "Stopped");
            notify_status_change(ETH_W5500_STATUS_STOPPED);
            break;

        default:
            break;
    }
}

static void ip_event_handler(void *arg, esp_event_base_t event_base,
                              int32_t event_id, void *event_data)
{
    if (event_id == IP_EVENT_ETH_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        s_got_ip = true;
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
        notify_status_change(ETH_W5500_STATUS_GOT_IP);
    } else if (event_id == IP_EVENT_ETH_LOST_IP) {
        s_got_ip = false;
        ESP_LOGW(TAG, "Lost IP");
        if (s_link_up) {
            notify_status_change(ETH_W5500_STATUS_LINK_UP);
        }
    }
}

/* ============================================================================
 * Public API - Initialization
 * ========================================================================== */

esp_err_t eth_w5500_init(const eth_w5500_config_t *config)
{
    if (s_eth_handle) {
        ESP_LOGW(TAG, "Already initialized");
        return ESP_ERR_INVALID_STATE;
    }

    // Store config
    if (config) {
        s_config = *config;
    } else {
        eth_w5500_config_t defaults = ETH_W5500_DEFAULT_CONFIG();
        s_config = defaults;
    }

    // Validate SPI clock
    if (s_config.spi_clock_mhz < 8 || s_config.spi_clock_mhz > 25) {
        ESP_LOGE(TAG, "SPI clock must be 8-25 MHz");
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t ret;

    // Create default event loop if needed
    ret = esp_event_loop_create_default();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Event loop create failed: %s", esp_err_to_name(ret));
        return ret;
    }

    // Install GPIO ISR service if needed
    ret = gpio_install_isr_service(0);
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "GPIO ISR install failed: %s", esp_err_to_name(ret));
        return ret;
    }

    // Determine SPI host
    int spi_host = (s_config.spi_host >= 0) ? s_config.spi_host : SPI2_HOST;
    s_spi_host_used = spi_host;

    // Initialize SPI bus if needed
    bool use_external_bus = (s_config.spi_mosi < 0 && s_config.spi_miso < 0 && s_config.spi_clk < 0);

    if (!use_external_bus) {
        spi_bus_config_t bus_cfg = {
            .mosi_io_num = s_config.spi_mosi,
            .miso_io_num = s_config.spi_miso,
            .sclk_io_num = s_config.spi_clk,
            .quadwp_io_num = -1,
            .quadhd_io_num = -1,
            .max_transfer_sz = 4096,
        };

        ret = spi_bus_initialize(spi_host, &bus_cfg, SPI_DMA_CH_AUTO);
        if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
            ESP_LOGE(TAG, "SPI bus init failed: %s", esp_err_to_name(ret));
            return ret;
        }
        s_spi_bus_initialized = (ret == ESP_OK);
        ESP_LOGI(TAG, "SPI bus initialized (host %d)", spi_host);
    } else {
        ESP_LOGI(TAG, "Using external SPI bus (host %d)", spi_host);
        s_spi_bus_initialized = false;
    }

    // SPI device config
    static spi_device_interface_config_t devcfg;
    memset(&devcfg, 0, sizeof(devcfg));
    devcfg.mode = 0;
    devcfg.clock_speed_hz = s_config.spi_clock_mhz * 1000 * 1000;
    devcfg.queue_size = 20;
    devcfg.spics_io_num = s_config.spi_cs;

    // W5500 MAC/PHY config
    eth_w5500_config_t w5500_cfg = ETH_W5500_DEFAULT_CONFIG((spi_host_device_t)spi_host, &devcfg);
    w5500_cfg.int_gpio_num = s_config.int_gpio;
    if (s_config.int_gpio < 0) {
        w5500_cfg.poll_period_ms = 2;  // Polling mode
    }

    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
    mac_cfg.rx_task_stack_size = 4096;

    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.reset_gpio_num = s_config.reset_gpio;

    // Create MAC and PHY
    esp_eth_mac_t *mac = esp_eth_mac_new_w5500(&w5500_cfg, &mac_cfg);
    if (!mac) {
        ESP_LOGE(TAG, "MAC create failed");
        return ESP_FAIL;
    }

    esp_eth_phy_t *phy = esp_eth_phy_new_w5500(&phy_cfg);
    if (!phy) {
        ESP_LOGE(TAG, "PHY create failed");
        mac->del(mac);
        return ESP_FAIL;
    }

    // Install driver
    esp_eth_config_t eth_cfg = ETH_DEFAULT_CONFIG(mac, phy);
    ret = esp_eth_driver_install(&eth_cfg, &s_eth_handle);
    if (ret != ESP_OK || !s_eth_handle) {
        ESP_LOGE(TAG, "Driver install failed: %s", esp_err_to_name(ret));
        return ret;
    }

    // Set MAC address
    uint8_t mac_addr[6];
    if (s_config.mac_addr) {
        memcpy(mac_addr, s_config.mac_addr, 6);
    } else {
        // Try efuse ETH MAC, fallback to WiFi MAC with modification
        if (esp_read_mac(mac_addr, ESP_MAC_ETH) != ESP_OK) {
            esp_read_mac(mac_addr, ESP_MAC_WIFI_STA);
            mac_addr[5] ^= 0x01;  // Modify to make unique
        }
    }
    esp_eth_ioctl(s_eth_handle, ETH_CMD_S_MAC_ADDR, mac_addr);

    // Register event handlers
    ret = esp_event_handler_instance_register(ETH_EVENT, ESP_EVENT_ANY_ID,
                                               &eth_event_handler, NULL, &s_eth_event_instance);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "ETH event register failed");
        return ret;
    }

    ret = esp_event_handler_instance_register(IP_EVENT, ESP_EVENT_ANY_ID,
                                               &ip_event_handler, NULL, &s_ip_event_instance);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "IP event register failed");
        return ret;
    }

    // Initialize netif
    ret = esp_netif_init();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "netif init failed");
        return ret;
    }

    // Create netif
    esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
    s_eth_netif = esp_netif_new(&netif_cfg);
    if (!s_eth_netif) {
        ESP_LOGE(TAG, "netif create failed");
        return ESP_FAIL;
    }

    // Set hostname
    if (s_config.hostname && strlen(s_config.hostname) > 0) {
        strncpy(s_hostname, s_config.hostname, sizeof(s_hostname) - 1);
    }
    esp_netif_set_hostname(s_eth_netif, s_hostname);

    // Attach netif glue
    s_glue_handle = esp_eth_new_netif_glue(s_eth_handle);
    if (!s_glue_handle) {
        ESP_LOGE(TAG, "Glue create failed");
        return ESP_FAIL;
    }

    ret = esp_netif_attach(s_eth_netif, s_glue_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Netif attach failed");
        return ret;
    }

    // Configure IP
    if (!s_config.use_dhcp && s_config.static_ip != 0) {
        esp_netif_dhcpc_stop(s_eth_netif);

        esp_netif_ip_info_t ip_info = {
            .ip.addr = s_config.static_ip,
            .gw.addr = s_config.static_gateway,
            .netmask.addr = s_config.static_netmask,
        };
        esp_netif_set_ip_info(s_eth_netif, &ip_info);

        if (s_config.static_dns != 0) {
            ip_addr_t dns;
            dns.type = IPADDR_TYPE_V4;
            dns.u_addr.ip4.addr = s_config.static_dns;
            dns_setserver(0, &dns);
        }
    }

    ESP_LOGI(TAG, "Initialized");
    return ESP_OK;
}

void eth_w5500_deinit(void)
{
    if (!s_eth_handle) {
        return;
    }

    ESP_LOGI(TAG, "Deinitializing...");

    // Stop DHCP
    if (s_eth_netif) {
        esp_netif_dhcpc_stop(s_eth_netif);
    }

    // Stop driver
    esp_eth_stop(s_eth_handle);
    vTaskDelay(pdMS_TO_TICKS(100));

    // Delete glue
    if (s_glue_handle) {
        esp_eth_del_netif_glue(s_glue_handle);
        s_glue_handle = NULL;
    }

    // Destroy netif
    if (s_eth_netif) {
        esp_netif_destroy(s_eth_netif);
        s_eth_netif = NULL;
    }

    vTaskDelay(pdMS_TO_TICKS(100));

    // Uninstall driver
    esp_eth_driver_uninstall(s_eth_handle);
    s_eth_handle = NULL;

    // Unregister events
    if (s_eth_event_instance) {
        esp_event_handler_instance_unregister(ETH_EVENT, ESP_EVENT_ANY_ID, s_eth_event_instance);
        s_eth_event_instance = NULL;
    }
    if (s_ip_event_instance) {
        esp_event_handler_instance_unregister(IP_EVENT, ESP_EVENT_ANY_ID, s_ip_event_instance);
        s_ip_event_instance = NULL;
    }

    // Free SPI bus if we initialized it
    if (s_spi_bus_initialized && s_spi_host_used >= 0) {
        spi_bus_free(s_spi_host_used);
        s_spi_bus_initialized = false;
    }

    s_link_up = false;
    s_got_ip = false;
    s_status = ETH_W5500_STATUS_STOPPED;

    ESP_LOGI(TAG, "Deinitialized");
}

esp_err_t eth_w5500_start(void)
{
    if (!s_eth_handle) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_eth_start(s_eth_handle);
}

esp_err_t eth_w5500_stop(void)
{
    if (!s_eth_handle) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_eth_stop(s_eth_handle);
}

/* ============================================================================
 * Public API - Status
 * ========================================================================== */

eth_w5500_status_t eth_w5500_get_status(void)
{
    return s_status;
}

bool eth_w5500_link_up(void)
{
    return s_link_up;
}

bool eth_w5500_has_ip(void)
{
    return s_got_ip;
}

bool eth_w5500_is_connected(void)
{
    return s_link_up && s_got_ip;
}

void eth_w5500_get_info(eth_w5500_info_t *info)
{
    if (!info) return;

    memset(info, 0, sizeof(*info));
    info->status = s_status;
    info->link_up = s_link_up;

    if (s_eth_netif) {
        esp_netif_ip_info_t ip_info;
        if (esp_netif_get_ip_info(s_eth_netif, &ip_info) == ESP_OK) {
            info->ip_addr = ip_info.ip.addr;
            info->gateway = ip_info.gw.addr;
            info->netmask = ip_info.netmask.addr;
        }

        const ip_addr_t *dns = dns_getserver(0);
        if (dns) {
            info->dns = dns->u_addr.ip4.addr;
        }
    }

    if (s_eth_handle) {
        esp_eth_ioctl(s_eth_handle, ETH_CMD_G_MAC_ADDR, info->mac);

        eth_speed_t speed = ETH_SPEED_10M;
        if (esp_eth_ioctl(s_eth_handle, ETH_CMD_G_SPEED, &speed) == ESP_OK) {
            info->link_speed = (speed == ETH_SPEED_100M) ? 100 : 10;
        }
    }
}

uint32_t eth_w5500_get_ip(void)
{
    if (!s_eth_netif) return 0;

    esp_netif_ip_info_t ip_info;
    if (esp_netif_get_ip_info(s_eth_netif, &ip_info) == ESP_OK) {
        return ip_info.ip.addr;
    }
    return 0;
}

esp_netif_t *eth_w5500_get_netif(void)
{
    return s_eth_netif;
}

const char *eth_w5500_get_hostname(void)
{
    const char *hostname = NULL;
    if (s_eth_netif && esp_netif_get_hostname(s_eth_netif, &hostname) == ESP_OK) {
        return hostname;
    }
    return s_hostname;
}

esp_err_t eth_w5500_set_hostname(const char *hostname)
{
    if (!hostname) return ESP_ERR_INVALID_ARG;

    strncpy(s_hostname, hostname, sizeof(s_hostname) - 1);

    if (s_eth_netif) {
        return esp_netif_set_hostname(s_eth_netif, s_hostname);
    }
    return ESP_OK;
}

/* ============================================================================
 * Public API - DHCP Control
 * ========================================================================== */

esp_err_t eth_w5500_dhcp_start(void)
{
    if (!s_eth_netif) return ESP_ERR_INVALID_STATE;
    return esp_netif_dhcpc_start(s_eth_netif);
}

esp_err_t eth_w5500_dhcp_stop(void)
{
    if (!s_eth_netif) return ESP_ERR_INVALID_STATE;
    return esp_netif_dhcpc_stop(s_eth_netif);
}

esp_err_t eth_w5500_set_static_ip(uint32_t ip, uint32_t gateway, uint32_t netmask, uint32_t dns)
{
    if (!s_eth_netif) return ESP_ERR_INVALID_STATE;

    esp_err_t ret = esp_netif_dhcpc_stop(s_eth_netif);
    if (ret != ESP_OK && ret != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        return ret;
    }

    esp_netif_ip_info_t ip_info = {
        .ip.addr = ip,
        .gw.addr = gateway,
        .netmask.addr = netmask,
    };

    ret = esp_netif_set_ip_info(s_eth_netif, &ip_info);
    if (ret != ESP_OK) return ret;

    if (dns != 0) {
        ip_addr_t dns_addr;
        dns_addr.type = IPADDR_TYPE_V4;
        dns_addr.u_addr.ip4.addr = dns;
        dns_setserver(0, &dns_addr);
    }

    return ESP_OK;
}

/* ============================================================================
 * Public API - Callbacks
 * ========================================================================== */

void eth_w5500_on_status_change(eth_w5500_callback_t callback, void *user_ctx)
{
    s_callback = callback;
    s_callback_ctx = user_ctx;
}

/* ============================================================================
 * Public API - Utility
 * ========================================================================== */

bool eth_w5500_wait_for_ip(uint32_t timeout_ms)
{
    uint32_t start = (uint32_t)(esp_timer_get_time() / 1000);

    while (1) {
        if (s_link_up && s_got_ip) {
            return true;
        }

        if (timeout_ms > 0) {
            uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
            if ((now - start) >= timeout_ms) {
                return false;
            }
        }

        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

const char *eth_w5500_ip_to_str(uint32_t ip)
{
    static char buf[16];
    snprintf(buf, sizeof(buf), "%d.%d.%d.%d",
             (int)(ip & 0xFF),
             (int)((ip >> 8) & 0xFF),
             (int)((ip >> 16) & 0xFF),
             (int)((ip >> 24) & 0xFF));
    return buf;
}
