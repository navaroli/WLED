#ifdef WLED_QEMU_SIM

#include "qemu_openeth.h"
#include <Arduino.h>
#include <string.h>
#include "esp_err.h"
#include "esp_eth.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_system.h"

static esp_eth_handle_t s_eth_handle = nullptr;
static esp_netif_t*     s_eth_netif  = nullptr;
static bool             s_inited     = false;
static volatile bool    s_link_up    = false;
static volatile bool    s_got_ip     = false;
static uint32_t         s_ip         = 0;
static uint32_t         s_mask       = 0;
static uint32_t         s_gw         = 0;
static uint8_t          s_mac[6]     = {0x02, 0x17, 0x65, 0x0B, 0x51, 0x32};

static void qemuEthEventHandler(void* arg, esp_event_base_t event_base,
                                int32_t event_id, void* event_data) {
  (void)arg;
  if (event_base == ETH_EVENT) {
    switch (event_id) {
      case ETHERNET_EVENT_CONNECTED:
        s_link_up = true;
        Serial.println(F("[qemu_openeth] Link UP"));
        break;
      case ETHERNET_EVENT_DISCONNECTED:
        s_link_up = false;
        s_got_ip  = false;
        s_ip = s_mask = s_gw = 0;
        Serial.println(F("[qemu_openeth] Link DOWN"));
        break;
      case ETHERNET_EVENT_START:
        Serial.println(F("[qemu_openeth] MAC started"));
        break;
      case ETHERNET_EVENT_STOP:
        s_link_up = false;
        s_got_ip  = false;
        Serial.println(F("[qemu_openeth] MAC stopped"));
        break;
      default:
        break;
    }
  } else if (event_base == IP_EVENT && event_id == IP_EVENT_ETH_GOT_IP) {
    const ip_event_got_ip_t* event = static_cast<const ip_event_got_ip_t*>(event_data);
    s_ip     = event->ip_info.ip.addr;
    s_mask   = event->ip_info.netmask.addr;
    s_gw     = event->ip_info.gw.addr;
    s_got_ip = (s_ip != 0);
    Serial.printf("[qemu_openeth] Got IP: %s (GW: %s)\n",
                  IPAddress(s_ip).toString().c_str(),
                  IPAddress(s_gw).toString().c_str());
  }
}

bool qemuOpenEthInit() {
  if (s_inited) return true;

  esp_err_t err = esp_netif_init();
  if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
    Serial.printf("[qemu_openeth] esp_netif_init failed: %d\n", (int)err);
    return false;
  }

  err = esp_event_loop_create_default();
  if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
    Serial.printf("[qemu_openeth] esp_event_loop_create_default failed: %d\n", (int)err);
    return false;
  }

  if (!s_eth_netif) {
    esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
    s_eth_netif = esp_netif_new(&netif_cfg);
    if (!s_eth_netif) {
      Serial.println(F("[qemu_openeth] esp_netif_new failed"));
      return false;
    }
    esp_eth_set_default_handlers(s_eth_netif);
    esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, &qemuEthEventHandler, nullptr);
    esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, &qemuEthEventHandler, nullptr);
  }

  eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
  mac_config.rx_task_stack_size = 4096;
  esp_eth_mac_t* mac = esp_eth_mac_new_openeth(&mac_config);
  if (!mac) {
    Serial.println(F("[qemu_openeth] esp_eth_mac_new_openeth failed"));
    return false;
  }

  eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();
  phy_config.phy_addr       = ESP_ETH_PHY_ADDR_AUTO;
  phy_config.reset_gpio_num = -1;
  esp_eth_phy_t* phy = esp_eth_phy_new_dp83848(&phy_config);
  if (!phy) {
    Serial.println(F("[qemu_openeth] esp_eth_phy_new_dp83848 failed"));
    return false;
  }

  esp_eth_config_t eth_config = ETH_DEFAULT_CONFIG(mac, phy);
  eth_config.check_link_period_ms = 500;
  err = esp_eth_driver_install(&eth_config, &s_eth_handle);
  if (err != ESP_OK) {
    Serial.printf("[qemu_openeth] esp_eth_driver_install failed: %d\n", (int)err);
    return false;
  }

  // Ensure deterministic locally-administered MAC if QEMU eFuse MAC is empty
  uint8_t hwMac[6] = {0};
  if (esp_eth_ioctl(s_eth_handle, ETH_CMD_G_MAC_ADDR, hwMac) == ESP_OK) {
    uint8_t nonzero = 0;
    for (int i = 0; i < 6; i++) nonzero |= hwMac[i];
    if (nonzero) {
      memcpy(s_mac, hwMac, 6);
    } else {
      esp_eth_ioctl(s_eth_handle, ETH_CMD_S_MAC_ADDR, s_mac);
    }
  }

  err = esp_netif_attach(s_eth_netif, esp_eth_new_netif_glue(s_eth_handle));
  if (err != ESP_OK) {
    Serial.printf("[qemu_openeth] esp_netif_attach failed: %d\n", (int)err);
    return false;
  }

  err = esp_eth_start(s_eth_handle);
  if (err != ESP_OK) {
    Serial.printf("[qemu_openeth] esp_eth_start failed: %d\n", (int)err);
    return false;
  }

  s_inited = true;
  Serial.println(F("[qemu_openeth] Initialized OpenEth MAC + DP83848 PHY"));
  return true;
}

bool qemuOpenEthConnected() {
  return s_link_up && s_got_ip && (s_ip != 0);
}

IPAddress qemuOpenEthLocalIP() {
  return s_got_ip ? IPAddress(s_ip) : IPAddress((uint32_t)0);
}

IPAddress qemuOpenEthSubnetMask() {
  return s_got_ip ? IPAddress(s_mask) : IPAddress(255, 255, 255, 0);
}

IPAddress qemuOpenEthGatewayIP() {
  return s_got_ip ? IPAddress(s_gw) : IPAddress((uint32_t)0);
}

void qemuOpenEthLocalMAC(uint8_t* mac) {
  if (mac) memcpy(mac, s_mac, 6);
}

#endif // WLED_QEMU_SIM
