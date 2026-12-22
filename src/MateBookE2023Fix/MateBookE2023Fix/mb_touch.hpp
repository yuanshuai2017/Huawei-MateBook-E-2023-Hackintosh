//
//  mb_touch.hpp
//  MateBookE2023Fix
//
//  OLED Touchscreen (USB 12d1:10b8 IF0) hybrid pointer + VoodooInput MT2 gesture
//  subsystem, mirroring LnlI2CTouch v5.1 behavior with live sysctl controls.
//

#ifndef MB_TOUCH_HPP
#define MB_TOUCH_HPP

#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOReturn.h>
#include <stddef.h>
#include <stdint.h>

namespace MBTouch {

using ParseReportDescFn = IOReturn (*)(void *dev, IOMemoryDescriptor *report, uint32_t options);
using HandleReportTimeFn = IOReturn (*)(void *dev, uint64_t ts, IOMemoryDescriptor *report, uint32_t rtype, uint32_t opts);

void init(bool debugLog);

bool isTouchScreenIf0Desc(const uint8_t *buf, size_t len);

// Returns true if IF0 touchscreen descriptor was reshaped and original parser was invoked.
bool tryReshapeDescriptor(void *dev, const uint8_t *raw, size_t len, uint32_t options,
                          ParseReportDescFn orgFn, uint32_t *setPropCounter, IOReturn &outRet);

// Returns true if IF0 RID 0x01 touchscreen report was consumed & translated.
bool tryHandleReport(void *dev, uint64_t ts, IOMemoryDescriptor *report, uint32_t rtype, uint32_t opts,
                     const uint8_t *buf, size_t len, HandleReportTimeFn orgFn, IOReturn &outRet);

} // namespace MBTouch

#endif // MB_TOUCH_HPP
