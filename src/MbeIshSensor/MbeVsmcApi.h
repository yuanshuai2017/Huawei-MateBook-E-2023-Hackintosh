// SPDX-License-Identifier: MIT
// MbeVsmcApi.h — Binary-exact minimal VirtualSMC 1.3.9 plugin ABI declarations
// (matches VirtualSMC.kext 1.3.9 in EFI_DSI_Stage1/EFI/OC/Kexts, zero Lilu hooks).

#ifndef MBE_VSMC_API_H
#define MBE_VSMC_API_H

#include <IOKit/IOService.h>
#include <stddef.h>
#include <stdint.h>

using SMC_DATA           = uint8_t;
using SMC_DATA_SIZE      = uint8_t;
using SMC_KEY            = uint32_t;
using SMC_KEY_TYPE       = uint32_t;
using SMC_KEY_ATTRIBUTES = uint8_t;
using SMC_RESULT         = uint8_t;

enum SerializeLevel : uint32_t {
	kVsmcSerializeNone   = 0,
	kVsmcSerializeNormal = 1,
	kVsmcSerializeHidden = 2,
};

constexpr SMC_KEY vsmcMakeId(char a, char b, char c, char d) {
	return (uint32_t)(uint8_t)a |
	       ((uint32_t)(uint8_t)b << 8) |
	       ((uint32_t)(uint8_t)c << 16) |
	       ((uint32_t)(uint8_t)d << 24);
}

struct VirtualSMCKeyValue {
	static void deleter(VirtualSMCKeyValue &);
};

template <typename T, void (*D)(T)>
class evector {
public:
	void  *ptr   = nullptr;
	size_t cnt   = 0;
	size_t alloc = 0;
};

class VirtualSMCValue {
public:
	SMC_DATA           data[120] {};
	SMC_DATA_SIZE      size {0};
	SMC_KEY_TYPE       type {0};
	SMC_KEY_ATTRIBUTES attr {0};
	SerializeLevel     serializeLevel {kVsmcSerializeNone};

	virtual SMC_RESULT readAccess() { return 0; }
	virtual SMC_RESULT writeAccess() { return 0; }
	virtual SMC_RESULT update(const SMC_DATA *src);
	virtual ~VirtualSMCValue() {}
};

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
static_assert(sizeof(VirtualSMCValue) == 0x90, "VirtualSMCValue must be 0x90 bytes");
static_assert(__builtin_offsetof(VirtualSMCValue, data) == 0x08, "VirtualSMCValue::data offset mismatch");
static_assert(__builtin_offsetof(VirtualSMCValue, size) == 0x80, "VirtualSMCValue::size offset mismatch");
static_assert(__builtin_offsetof(VirtualSMCValue, type) == 0x84, "VirtualSMCValue::type offset mismatch");
static_assert(__builtin_offsetof(VirtualSMCValue, attr) == 0x88, "VirtualSMCValue::attr offset mismatch");
static_assert(__builtin_offsetof(VirtualSMCValue, serializeLevel) == 0x8c, "VirtualSMCValue::serializeLevel offset mismatch");
#pragma clang diagnostic pop

namespace VirtualSMCAPI {

constexpr size_t Version = 1;
constexpr const char *SubmitPlugin = "VirtualSMCSubmitPlugin";
constexpr uint8_t SmcEventALSChange = 0x2A;

using KeyStorage = evector<VirtualSMCKeyValue &, VirtualSMCKeyValue::deleter>;

struct Plugin {
	const char *product = nullptr;
	size_t version = 0;
	size_t apiVersion = Version;
	KeyStorage data {};
	KeyStorage dataHidden {};
};

static_assert(sizeof(Plugin) == 0x48, "VirtualSMCAPI::Plugin must be 0x48 bytes");
static_assert(__builtin_offsetof(Plugin, apiVersion) == 0x10, "Plugin::apiVersion offset mismatch");
static_assert(__builtin_offsetof(Plugin, data) == 0x18, "Plugin::data offset mismatch");

IONotifier *registerHandler(bool (*handler)(void *, void *, IOService *, IONotifier *), void *target);
VirtualSMCValue *valueWithData(const SMC_DATA *data, SMC_DATA_SIZE size, SMC_KEY_TYPE type,
                               VirtualSMCValue *val = nullptr, SMC_KEY_ATTRIBUTES attr = 0x80,
                               SerializeLevel serializeLevel = kVsmcSerializeNone);
bool addKey(SMC_KEY key, KeyStorage &storage, VirtualSMCValue *val);
void postInterrupt(uint8_t event, const void *data, uint32_t dataSize);

} // namespace VirtualSMCAPI

#endif // MBE_VSMC_API_H
