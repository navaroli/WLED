#pragma once

#ifdef WLED_QEMU_SIM

#include <IPAddress.h>
#include <stdint.h>

bool      qemuOpenEthInit();
bool      qemuOpenEthConnected();
IPAddress qemuOpenEthLocalIP();
IPAddress qemuOpenEthSubnetMask();
IPAddress qemuOpenEthGatewayIP();
void      qemuOpenEthLocalMAC(uint8_t* mac);

#endif // WLED_QEMU_SIM
