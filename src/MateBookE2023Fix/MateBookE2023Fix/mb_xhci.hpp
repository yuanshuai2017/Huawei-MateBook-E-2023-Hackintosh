//
//  mb_xhci.hpp
//  MateBookE2023Fix
//
//  Intel Alder Lake-U PCH XHCI (8086:51ED, 00:14.0) interrupt watchdog,
//  hardware register telemetry, and automatic stall recovery.
//

#pragma once

#include <mach/vm_types.h>

namespace MBXHCI {
    void init(bool debugLog);
    void registerUsbHostPortSymbols(mach_vm_address_t forcePowerAddr, mach_vm_address_t resetAddr);
}
