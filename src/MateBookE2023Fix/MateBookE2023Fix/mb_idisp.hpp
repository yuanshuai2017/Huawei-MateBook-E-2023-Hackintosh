//
//  mb_idisp.hpp
//  MateBookE2023Fix
//

#ifndef MB_IDISP_HPP
#define MB_IDISP_HPP

#include <Headers/kern_patcher.hpp>

namespace MBiDisp {
    void init(bool readOnly, bool debugLog);
    void onIOHDAFamilyLoaded(KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size);
    void onAppleHDAControllerLoaded(KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size);
    void onAppleHDALoaded(KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size);
}

#endif /* MB_IDISP_HPP */
