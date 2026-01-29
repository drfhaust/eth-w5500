/**
 * @file eth_w5500.h
 * @brief W5500 Ethernet driver for ESP-IDF (pure ESP-IDF, no Arduino)
 *
 * Features:
 * - Simple struct-based configuration
 * - External SPI bus support
 * - DHCP and static IP
 * - Link status callbacks
 * - IPv6 support (optional)
 *
 * @author Olaifa Oluwadara Daniel
 * @license MIT
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_netif.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * Configuration
 * ========================================================================== */

/**
 * @brief W5500 Ethernet configuration
 */
typedef struct {
    // SPI pins (-1 to skip pin and use external bus)
    int spi_mosi;               /**< SPI MOSI pin (-1 if using external bus) */
    int spi_miso;               /**< SPI MISO pin (-1 if using external bus) */
    int spi_clk;                /**< SPI CLK pin (-1 if using external bus) */
    int spi_cs;                 /**< SPI CS pin (required) */
    int spi_host;               /**< SPI host (-1 = SPI2_HOST, or SPI2_HOST/SPI3_HOST) */
    int spi_clock_mhz;          /**< SPI clock speed in MHz (8-25, default 25) */

    // Optional pins
    int int_gpio;               /**< Interrupt GPIO (-1 = polling mode, recommended) */
    int reset_gpio;             /**< Reset GPIO (-1 = no hardware reset) */

    // MAC address (NULL = use default/efuse MAC)
    uint8_t *mac_addr;          /**< Custom MAC address (6 bytes) or NULL */

    // Network
    const char *hostname;       /**< Hostname (NULL = "esp32-w5500") */
    bool use_dhcp;              /**< true = DHCP, false = static IP */

    // Static IP config (ignored if use_dhcp = true)
    uint32_t static_ip;         /**< Static IP address */
    uint32_t static_gateway;    /**< Gateway address */
    uint32_t static_netmask;    /**< Netmask */
    uint32_t static_dns;        /**< DNS server (optional) */
} eth_w5500_config_t;

/**
 * @brief Default configuration macro
 */
#define ETH_W5500_DEFAULT_CONFIG() { \
    .spi_mosi = 23, \
    .spi_miso = 19, \
    .spi_clk = 18, \
    .spi_cs = 5, \
    .spi_host = -1, \
    .spi_clock_mhz = 25, \
    .int_gpio = -1, \
    .reset_gpio = -1, \
    .mac_addr = NULL, \
    .hostname = NULL, \
    .use_dhcp = true, \
}

/**
 * @brief Configuration with external SPI bus
 * @param host SPI host (SPI2_HOST or SPI3_HOST)
 * @param cs_pin CS GPIO pin
 */
#define ETH_W5500_EXTERNAL_SPI(host, cs_pin) { \
    .spi_mosi = -1, \
    .spi_miso = -1, \
    .spi_clk = -1, \
    .spi_cs = cs_pin, \
    .spi_host = host, \
    .spi_clock_mhz = 25, \
    .int_gpio = -1, \
    .reset_gpio = -1, \
    .mac_addr = NULL, \
    .hostname = NULL, \
    .use_dhcp = true, \
}

/* ============================================================================
 * Status
 * ========================================================================== */

/**
 * @brief Ethernet status codes
 */
typedef enum {
    ETH_W5500_STATUS_STOPPED = 0,   /**< Driver not running */
    ETH_W5500_STATUS_STARTED,       /**< Driver started, no link */
    ETH_W5500_STATUS_LINK_UP,       /**< Link up, waiting for IP */
    ETH_W5500_STATUS_GOT_IP,        /**< Connected with IP address */
    ETH_W5500_STATUS_ERROR,         /**< Error state */
} eth_w5500_status_t;

/**
 * @brief Ethernet info structure
 */
typedef struct {
    eth_w5500_status_t status;  /**< Current status */
    uint32_t ip_addr;           /**< IP address (0 if none) */
    uint32_t gateway;           /**< Gateway address */
    uint32_t netmask;           /**< Netmask */
    uint32_t dns;               /**< DNS server */
    uint8_t mac[6];             /**< MAC address */
    uint8_t link_speed;         /**< Link speed (10 or 100 Mbps) */
    bool link_up;               /**< Link status */
} eth_w5500_info_t;

/* ============================================================================
 * Initialization
 * ========================================================================== */

/**
 * @brief Initialize W5500 Ethernet
 *
 * @param config Configuration (NULL for defaults)
 * @return ESP_OK on success
 */
esp_err_t eth_w5500_init(const eth_w5500_config_t *config);

/**
 * @brief Deinitialize and stop Ethernet
 */
void eth_w5500_deinit(void);

/**
 * @brief Start Ethernet driver
 * @return ESP_OK on success
 */
esp_err_t eth_w5500_start(void);

/**
 * @brief Stop Ethernet driver
 * @return ESP_OK on success
 */
esp_err_t eth_w5500_stop(void);

/* ============================================================================
 * Status
 * ========================================================================== */

/**
 * @brief Get current status
 */
eth_w5500_status_t eth_w5500_get_status(void);

/**
 * @brief Check if link is up
 */
bool eth_w5500_link_up(void);

/**
 * @brief Check if we have an IP address
 */
bool eth_w5500_has_ip(void);

/**
 * @brief Check if connected (link up + IP)
 */
bool eth_w5500_is_connected(void);

/**
 * @brief Get full info
 */
void eth_w5500_get_info(eth_w5500_info_t *info);

/**
 * @brief Get IP address as uint32_t
 */
uint32_t eth_w5500_get_ip(void);

/**
 * @brief Get the esp_netif handle (for advanced use)
 */
esp_netif_t *eth_w5500_get_netif(void);

/**
 * @brief Get hostname
 */
const char *eth_w5500_get_hostname(void);

/**
 * @brief Set hostname
 */
esp_err_t eth_w5500_set_hostname(const char *hostname);

/* ============================================================================
 * DHCP Control
 * ========================================================================== */

/**
 * @brief Start DHCP client
 */
esp_err_t eth_w5500_dhcp_start(void);

/**
 * @brief Stop DHCP client
 */
esp_err_t eth_w5500_dhcp_stop(void);

/**
 * @brief Set static IP (stops DHCP)
 */
esp_err_t eth_w5500_set_static_ip(uint32_t ip, uint32_t gateway, uint32_t netmask, uint32_t dns);

/* ============================================================================
 * Callbacks
 * ========================================================================== */

/**
 * @brief Callback for status changes
 */
typedef void (*eth_w5500_callback_t)(eth_w5500_status_t status, void *user_ctx);

/**
 * @brief Register callback for status changes
 */
void eth_w5500_on_status_change(eth_w5500_callback_t callback, void *user_ctx);

/* ============================================================================
 * Utility
 * ========================================================================== */

/**
 * @brief Wait for connection (blocking)
 *
 * @param timeout_ms Timeout in ms (0 = wait forever)
 * @return true if connected, false if timeout
 */
bool eth_w5500_wait_for_ip(uint32_t timeout_ms);

/**
 * @brief Make IP address from octets
 */
#define ETH_W5500_IP4(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))

/**
 * @brief Format IP to string (uses static buffer)
 */
const char *eth_w5500_ip_to_str(uint32_t ip);

#ifdef __cplusplus
}
#endif
