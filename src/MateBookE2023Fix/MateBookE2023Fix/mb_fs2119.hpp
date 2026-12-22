#ifndef MB_FS2119_HPP
#define MB_FS2119_HPP

#include <Headers/kern_api.hpp>

namespace MBFS2119 {
    void init(bool debugLog);
    mach_vm_address_t getExecuteVerbAddr();
}

#endif // MB_FS2119_HPP
