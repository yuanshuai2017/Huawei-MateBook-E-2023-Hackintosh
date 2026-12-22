#ifndef MB_KEYBOARD_HPP
#define MB_KEYBOARD_HPP

#include <Headers/kern_api.hpp>

namespace MBKeyboard {
    void init(bool debugLog);
    void resetInitReplayState();
}

#endif // MB_KEYBOARD_HPP
