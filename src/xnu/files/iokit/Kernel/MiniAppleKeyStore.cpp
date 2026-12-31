

#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOService.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <pexpert/pexpert.h>
#include <libkern/crypto/aes.h>
#include <sys/random.h>
#include <sys/systm.h>
#include <sys/proc.h>

#include "MiniDrivers.h"

enum {
	kAKSOpenCheck           = 0x00,
	kAKSCreateBag           = 0x02,
	kAKSSaveBag             = 0x03,
	kAKSUnloadBag           = 0x04,
	kAKSSetSystem           = 0x05,
	kAKSLoadBag             = 0x06,
	kAKSGetLockState        = 0x07,
	kAKSLockDevice          = 0x08,
	kAKSUnlockDevice        = 0x09,
	kAKSWrapKey             = 0x0a,
	kAKSUnwrapKey           = 0x0b,
	kAKSUnlockBag           = 0x0c,
	kAKSGetSystem           = 0x0e,
	kAKSGetDeviceState      = 0x11,
	kAKSGetBagUUID          = 0x17,
	kAKSAssertHold          = 0x1a,
	kAKSAssertDrop          = 0x1b,
	kAKSGetConfiguration    = 0x1f,
	kAKSLockDeviceNow       = 0x20,
	kAKSGetExtendedState    = 0x23,
	kAKSGeneration          = 0x28,
	kAKSAssertPromote       = 0x64,
	kAKSAssertConsume       = 0x65,
	kAKSNotifyStateSet      = 0x66,
	kAKSNotifyStateIsSet    = 0x67,
	kAKSPrewarm             = 0x73,
};

#define kAKSStateFlags          0x6

#define kAKSLockStateDisabled   3

static uint64_t gAKSLogged[4];
static bool     gAKSNotifyState;

static uint32_t gAKSLog;
static uint8_t  gAKSCalls[256];

static bool     gAKSProbe;
static bool     gAKSVerbose;

static uint32_t gAKSFlags = kAKSStateFlags;
static uint32_t gAKSLockState = kAKSLockStateDisabled;

#define redwood_host_keep_add(fmt, ...) IOLog(fmt "\n", ##__VA_ARGS__)

static size_t
derPut(uint8_t * buf, size_t length, const char * key, uint8_t value)
{
	size_t keyLength = strlen(key);

	buf[length++] = 0x30;
	buf[length++] = (uint8_t) (keyLength + 5);
	buf[length++] = 0x0c;
	buf[length++] = (uint8_t) keyLength;
	memcpy(buf + length, key, keyLength);
	length += keyLength;
	buf[length++] = 0x02;
	buf[length++] = 0x01;
	buf[length++] = value;
	return length;
}

static size_t
deviceState(uint8_t * buf)
{
	size_t length = 2;

	length = derPut(buf, length, "sb", 0);
	length = derPut(buf, length, "sr", 0);
	length = derPut(buf, length, "ss", gAKSFlags);
	length = derPut(buf, length, "sas", 0);
	length = derPut(buf, length, "sfa", 0);
	length = derPut(buf, length, "sgs", 0);
	length = derPut(buf, length, "sls", gAKSLockState);
	length = derPut(buf, length, "sgpe", 0);
	length = derPut(buf, length, "srcd", 0);
	buf[0] = 0x31;
	buf[1] = (uint8_t) (length - 2);
	return length;
}

static size_t
configuration(uint8_t * buf)
{
	size_t length = 2;

	length = derPut(buf, length, "bd", 0);
	length = derPut(buf, length, "gp", 0);
	length = derPut(buf, length, "mua", 10);
	buf[0] = 0x31;
	buf[1] = (uint8_t) (length - 2);
	return length;
}

static const uint8_t kZeroIV[16] = { 0 };
#define AES_ENC(in, out, ctx) aes_encrypt_cbc(in, kZeroIV, 1, out, ctx)
#define AES_DEC(in, out, ctx) aes_decrypt_cbc(in, kZeroIV, 1, out, ctx)

static const uint8_t kKWDefaultIV[8] = { 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6 };

static void
kwWrap(const uint8_t kek[32], const uint8_t * in, size_t length, uint8_t * out)
{
	aes_encrypt_ctx ctx;
	uint8_t b[16];
	size_t n = length / 8;

	aes_encrypt_key256(kek, &ctx);
	memcpy(b, kKWDefaultIV, 8);
	memmove(out + 8, in, length);
	for (size_t j = 0; j < 6; j++) {
		for (size_t i = 1; i <= n; i++) {
			uint64_t t = n * j + i;

			memcpy(b + 8, out + 8 * i, 8);
			AES_ENC(b, b, &ctx);
			for (int k = 0; k < 8; k++) {
				b[7 - k] ^= (uint8_t)(t >> (8 * k));
			}
			memcpy(out + 8 * i, b + 8, 8);
		}
	}
	memcpy(out, b, 8);
	memset(&ctx, 0, sizeof(ctx));
	memset(b, 0, sizeof(b));
}

static bool
kwUnwrap(const uint8_t kek[32], const uint8_t * in, size_t length, uint8_t * out)
{
	aes_decrypt_ctx ctx;
	uint8_t b[16];
	size_t n = length / 8 - 1;
	int differ = 0;

	aes_decrypt_key256(kek, &ctx);
	memcpy(b, in, 8);
	memmove(out, in + 8, length - 8);
	for (size_t j = 6; j-- > 0;) {
		for (size_t i = n; i >= 1; i--) {
			uint64_t t = n * j + i;

			for (int k = 0; k < 8; k++) {
				b[7 - k] ^= (uint8_t)(t >> (8 * k));
			}
			memcpy(b + 8, out + 8 * (i - 1), 8);
			AES_DEC(b, b, &ctx);
			memcpy(out + 8 * (i - 1), b + 8, 8);
		}
	}
	for (int k = 0; k < 8; k++) {
		differ |= b[k] ^ kKWDefaultIV[k];
	}
	memset(&ctx, 0, sizeof(ctx));
	memset(b, 0, sizeof(b));
	if (differ) {
		memset(out, 0, length - 8);
	}
	return differ == 0;
}

#define AKS_CLASSES             16
#define AKS_KEY                 32
#define AKS_BAGS                8
#define AKS_BAG_MAGIC           0x42574b52
#define AKS_BAG_VERSION         1

struct AKSBag {
	bool     used;
	uint32_t type;
	uint8_t  uuid[16];
	uint8_t  deviceKey[AKS_KEY];
	uint8_t  classKey[AKS_CLASSES][AKS_KEY];
};

struct AKSBagBlob {
	uint32_t magic, version, type, classes;
	uint8_t  uuid[16];
	uint8_t  deviceKey[AKS_KEY];
	uint8_t  wrapped[AKS_CLASSES * AKS_KEY + 8];
};

static uint32_t gAKSKeys;
static IOLock * gAKSLock;
static AKSBag   gAKSBag[AKS_BAGS];
static int      gAKSSystem = -1;

static AKSBag *
bagFor(uint64_t handle)
{
	if (handle == 0 && gAKSSystem >= 0) {
		handle = (uint64_t)gAKSSystem;
	}
	if (handle >= AKS_BAGS || !gAKSBag[handle].used) {
		return NULL;
	}
	return &gAKSBag[handle];
}

static int
bagSlot(void)
{
	for (int i = 1; i < AKS_BAGS; i++) {
		if (!gAKSBag[i].used) {
			return i;
		}
	}
	return -1;
}

static int
bagCreate(uint32_t type)
{
	int handle = bagSlot();
	AKSBag * bag;

	if (handle < 0) {
		return -1;
	}
	bag = &gAKSBag[handle];
	bag->used = true;
	bag->type = type;
	read_random(bag->uuid, sizeof(bag->uuid));
	bag->uuid[6] = (bag->uuid[6] & 0x0f) | 0x40;
	bag->uuid[8] = (bag->uuid[8] & 0x3f) | 0x80;
	read_random(bag->deviceKey, sizeof(bag->deviceKey));
	read_random(bag->classKey, sizeof(bag->classKey));
	return handle;
}

static size_t
bagSave(const AKSBag * bag, AKSBagBlob * blob)
{
	blob->magic = AKS_BAG_MAGIC;
	blob->version = AKS_BAG_VERSION;
	blob->type = bag->type;
	blob->classes = AKS_CLASSES;
	memcpy(blob->uuid, bag->uuid, sizeof(blob->uuid));
	memcpy(blob->deviceKey, bag->deviceKey, sizeof(blob->deviceKey));
	kwWrap(bag->deviceKey, &bag->classKey[0][0], sizeof(bag->classKey), blob->wrapped);
	return sizeof(*blob);
}

static int
bagLoad(const AKSBagBlob * blob, size_t length)
{
	int handle;
	AKSBag * bag;

	if (length != sizeof(*blob) || blob->magic != AKS_BAG_MAGIC || blob->version != AKS_BAG_VERSION ||
	    blob->classes != AKS_CLASSES) {
		return -1;
	}

	for (handle = 1; handle < AKS_BAGS; handle++) {
		if (handle != gAKSSystem && gAKSBag[handle].used &&
		    memcmp(gAKSBag[handle].uuid, blob->uuid, sizeof(blob->uuid)) == 0) {
			return handle;
		}
	}
	if ((handle = bagSlot()) < 0) {
		return -2;
	}
	bag = &gAKSBag[handle];
	if (!kwUnwrap(blob->deviceKey, blob->wrapped, sizeof(blob->wrapped), &bag->classKey[0][0])) {
		return -1;
	}
	bag->used = true;
	bag->type = blob->type;
	memcpy(bag->uuid, blob->uuid, sizeof(bag->uuid));
	memcpy(bag->deviceKey, blob->deviceKey, sizeof(bag->deviceKey));
	return handle;
}

static void
bagUnload(int handle)
{
	memset(&gAKSBag[handle], 0, sizeof(gAKSBag[handle]));
	if (gAKSSystem == handle) {
		gAKSSystem = -1;
	}
}

class AppleKeyStore : public IOService
{
	OSDeclareDefaultStructors(AppleKeyStore);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleKeyStore, IOService);

bool
AppleKeyStore::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "AppleKeyStoreUserClient");
	setName("AppleKeyStore");
	registerService();
	return true;
}

class AppleKeyStoreUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(AppleKeyStoreUserClient);

	static IOReturn answer(IOExternalMethodArguments * args, const uint8_t * bytes, size_t length);

	bool fDevice, fKeychainKeys;

public:
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
	IOReturn method(uint32_t selector, IOExternalMethodArguments * args);
	IOReturn keysMethod(uint32_t selector, IOExternalMethodArguments * args);
};

OSDefineMetaClassAndStructors(AppleKeyStoreUserClient, IOUserClient);

static bool
hasEntitlement(task_t task, const char * name)
{
	OSObject * value = IOUserClient::copyClientEntitlement(task, name);
	bool held = value == kOSBooleanTrue;

	OSSafeReleaseNULL(value);
	return held;
}

bool
AppleKeyStoreUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	fDevice = hasEntitlement(owningTask, "com.apple.keystore.device");
	fKeychainKeys = hasEntitlement(owningTask, "com.apple.keystore.access-keychain-keys");
	return true;
}

IOReturn
AppleKeyStoreUserClient::clientClose(void)
{
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

IOReturn
AppleKeyStoreUserClient::registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon)
{
	releaseNotificationPort(port);
	return kIOReturnSuccess;
}

static const uint8_t kWrapMark[4] = { 'H', 'K', 'w', 'r' };

static void
wrapMix(uint8_t * bytes, size_t length)
{
	for (size_t i = 0; i < length; i++) {
		bytes[i] ^= (uint8_t)(0x5a + 37 * i);
	}
}

IOReturn
AppleKeyStoreUserClient::answer(IOExternalMethodArguments * args, const uint8_t * bytes, size_t length)
{
	if (args->structureOutputDescriptor != NULL) {
		IOMemoryDescriptor * out = args->structureOutputDescriptor;
		IOReturn ret;

		if (out->getLength() < length) {
			return kIOReturnNoSpace;
		}
		ret = out->prepare();
		if (ret == kIOReturnSuccess) {
			out->writeBytes(0, bytes, length);
			out->complete();
			args->structureOutputDescriptorSize = (uint32_t) length;
		}
		return ret;
	}
	if (args->structureOutput == NULL || args->structureOutputSize < length) {
		return kIOReturnNoSpace;
	}
	memcpy(args->structureOutput, bytes, length);
	args->structureOutputSize = (uint32_t) length;
	return kIOReturnSuccess;
}

IOReturn
AppleKeyStoreUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	uint32_t structureIn = args->structureInputSize, structureOut = args->structureOutputSize;
	uint32_t scalarsOut = args->scalarOutputCount;
	IOReturn ret = method(selector, args);
	char procname[32] = "?", scalars[80] = "";
	size_t length = 0;

	if (!gAKSLog || selector >= 256 || gAKSCalls[selector] >= 24) {
		return ret;
	}
	gAKSCalls[selector]++;
	proc_selfname(procname, sizeof(procname));
	for (uint32_t i = 0; i < args->scalarInputCount && i < 6 && length < sizeof(scalars) - 20; i++) {
		length += snprintf(scalars + length, sizeof(scalars) - length, "%s%llx", i ? "," : "", args->scalarInput[i]);
	}
	IOLog("aks: %s[%d] sel 0x%x in [%s] struct %u/%s%u scalars out %u -> 0x%x\n", procname, proc_selfpid(), selector,
	    scalars, structureIn, args->structureOutputDescriptor ? "desc " : "", args->structureOutputDescriptor ?
	    (uint32_t)args->structureOutputDescriptor->getLength() : structureOut, scalarsOut, ret);
	if (gAKSCalls[selector] == 1) {
		redwood_host_keep_add("aks: first 0x%x by %s [%s] in %u -> 0x%x", selector, procname, scalars, structureIn, ret);
	}
	return ret;
}

IOReturn
AppleKeyStoreUserClient::keysMethod(uint32_t selector, IOExternalMethodArguments * args)
{
	const uint64_t * in = args->scalarInput;
	uint64_t * out = args->scalarOutput;
	IOReturn ret = kIOReturnSuccess;
	AKSBag * bag;
	int handle;

	switch (selector) {
	case kAKSCreateBag:
	case kAKSSaveBag:
	case kAKSLoadBag:
	case kAKSUnloadBag:
	case kAKSSetSystem:
		if (!fDevice) {
			goto refused;
		}
		break;
	case kAKSWrapKey:
	case kAKSUnwrapKey:
		if (!fDevice && !fKeychainKeys) {
			goto refused;
		}
		break;
	default:
		break;
	}

	switch (selector) {
	case kAKSCreateBag:
		if (args->scalarInputCount < 4 || args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		if (in[3] != 0) {

			IOLog("aks: a bag with a passcode (%llu bytes) is not made here\n", in[3]);
			return kIOReturnUnsupported;
		}
		IOLockLock(gAKSLock);
		handle = bagCreate((uint32_t)in[0]);
		IOLockUnlock(gAKSLock);
		if (handle < 0) {
			return kIOReturnNoResources;
		}
		out[0] = (uint64_t)handle;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kAKSSaveBag: {
		AKSBagBlob blob;
		size_t length = 0;

		if (args->scalarInputCount < 1) {
			return kIOReturnBadArgument;
		}
		IOLockLock(gAKSLock);
		if ((bag = bagFor(in[0])) != NULL) {
			length = bagSave(bag, &blob);
		}
		IOLockUnlock(gAKSLock);
		if (length == 0) {
			return kIOReturnNotFound;
		}
		ret = answer(args, (const uint8_t *)&blob, length);
		memset(&blob, 0, sizeof(blob));
		return ret;
	}

	case kAKSLoadBag: {
		AKSBagBlob blob;
		size_t length = args->structureInputSize;

		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		if (args->structureInputDescriptor != NULL) {
			length = args->structureInputDescriptor->getLength();
			if (length != sizeof(blob) || args->structureInputDescriptor->readBytes(0, &blob, length) != length) {
				return kIOReturnBadArgument;
			}
		} else if (args->structureInput != NULL && length == sizeof(blob)) {
			memcpy(&blob, args->structureInput, length);
		} else {
			IOLog("aks: a bag of %zu bytes is not one of ours\n", length);
			return kIOReturnBadArgument;
		}
		IOLockLock(gAKSLock);
		handle = bagLoad(&blob, length);
		IOLockUnlock(gAKSLock);
		memset(&blob, 0, sizeof(blob));
		if (handle < 0) {
			IOLog("aks: the bag does not load (%d)\n", handle);
			return handle == -2 ? kIOReturnNoResources : kIOReturnBadArgument;
		}
		out[0] = (uint64_t)handle;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;
	}

	case kAKSUnloadBag:
		if (args->scalarInputCount < 1) {
			return kIOReturnBadArgument;
		}
		IOLockLock(gAKSLock);
		if (in[0] != 0 && (int)in[0] == gAKSSystem) {
			ret = kIOReturnNotPermitted;
		} else if (in[0] != 0 && bagFor(in[0]) != NULL) {
			bagUnload((int)in[0]);
		} else {
			ret = kIOReturnNotFound;
		}
		IOLockUnlock(gAKSLock);
		return ret;

	case kAKSSetSystem:
		if (args->scalarInputCount < 1) {
			return kIOReturnBadArgument;
		}

		IOLockLock(gAKSLock);
		if (in[0] != 0 && (int)in[0] == gAKSSystem) {

		} else if (in[0] != 0 && (bag = bagFor(in[0])) != NULL) {
			int old = gAKSSystem;

			if (old >= 0) {
				bagUnload(old);
			}
			if ((handle = bagSlot()) >= 0) {
				gAKSBag[handle] = *bag;
				gAKSSystem = handle;
				redwood_host_keep_add("aks: the system bag set from handle %llu (now handle %d)", in[0], handle);
			} else {
				ret = kIOReturnNoResources;
			}
		} else {
			ret = kIOReturnNotFound;
		}
		IOLockUnlock(gAKSLock);
		return ret;

	case kAKSGetSystem:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}

		IOLockLock(gAKSLock);
		handle = gAKSSystem;
		IOLockUnlock(gAKSLock);
		if (handle < 0) {
			return kIOReturnNotFound;
		}
		out[0] = (uint64_t)handle;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kAKSGetBagUUID: {
		uint8_t uuid[16];

		if (args->scalarInputCount < 1) {
			return kIOReturnBadArgument;
		}
		IOLockLock(gAKSLock);
		if ((bag = bagFor(in[0])) != NULL) {
			memcpy(uuid, bag->uuid, sizeof(uuid));
		}
		IOLockUnlock(gAKSLock);
		return bag != NULL ? answer(args, uuid, sizeof(uuid)) : kIOReturnNotFound;
	}

	case kAKSWrapKey: {
		uint8_t key[64], wrapped[64 + 8];
		size_t length = args->structureInputSize;
		uint64_t keyClass;

		if (args->structureInput == NULL || length < 16 || length > sizeof(key) || length % 8 != 0 ||
		    args->scalarInputCount < 2) {
			return kIOReturnBadArgument;
		}
		keyClass = in[1] & 0xff;
		if (keyClass < 1 || keyClass > AKS_CLASSES) {
			return kIOReturnBadArgument;
		}
		memcpy(key, args->structureInput, length);
		IOLockLock(gAKSLock);
		if ((bag = bagFor(in[0])) != NULL) {
			kwWrap(bag->classKey[keyClass - 1], key, length, wrapped);
		}
		IOLockUnlock(gAKSLock);
		memset(key, 0, sizeof(key));
		if (bag == NULL) {
			return kIOReturnNotReady;
		}
		if (args->scalarOutputCount >= 1) {
			out[0] = in[1];
			args->scalarOutputCount = 1;
		}
		return answer(args, wrapped, length + 8);
	}

	case kAKSUnwrapKey: {
		uint8_t key[64];
		const uint8_t * wrapped = (const uint8_t *)args->structureInput;
		size_t length = args->structureInputSize;
		uint64_t keyClass;
		bool whole = false;

		if (wrapped == NULL || length <= 8 || length > 8 + sizeof(key) || args->scalarInputCount < 2) {
			return kIOReturnBadArgument;
		}
		keyClass = in[1] & 0xff;
		if (keyClass < 1 || keyClass > AKS_CLASSES) {
			return kIOReturnBadArgument;
		}
		IOLockLock(gAKSLock);
		if ((bag = bagFor(in[0])) != NULL && length % 8 == 0) {
			whole = kwUnwrap(bag->classKey[keyClass - 1], wrapped, length, key);
		}
		IOLockUnlock(gAKSLock);

		if (!whole && memcmp(wrapped, kWrapMark, sizeof(kWrapMark)) == 0) {
			memcpy(key, wrapped + 8, length - 8);
			wrapMix(key, length - 8);
			whole = true;
		} else if (bag == NULL) {
			return kIOReturnNotReady;
		} else if (!whole) {
			return kIOReturnNotPermitted;
		}
		ret = answer(args, key, length - 8);
		memset(key, 0, sizeof(key));
		return ret;
	}

	default:
		return kIOReturnInvalid;
	}

refused:
	if (selector < 256 && gAKSCalls[selector] < 24) {
		char procname[32] = "?";

		proc_selfname(procname, sizeof(procname));
		IOLog("aks: %s[%d] may not use selector 0x%x (no entitlement for it)\n", procname, proc_selfpid(), selector);
	}
	return kIOReturnNotPrivileged;
}

IOReturn
AppleKeyStoreUserClient::method(uint32_t selector, IOExternalMethodArguments * args)
{
	static const uint8_t bagUUID[16] = { 0x72, 0x65, 0x64, 0x77, 0x6f, 0x6f, 0x64, 0x00, 0x6b, 0x65, 0x79, 0x62, 0x61, 0x67, 0x00, 0x01 };
	uint8_t der[128];
	uint64_t * out = args->scalarOutput;

	if (gAKSKeys) {
		IOReturn ret = keysMethod(selector, args);

		if (ret != kIOReturnInvalid) {
			return ret;
		}
	}
	switch (selector) {
	case kAKSOpenCheck:
	case kAKSLockDevice:
	case kAKSLockDeviceNow:
	case kAKSUnlockDevice:
	case kAKSUnlockBag:
	case kAKSAssertHold:
	case kAKSAssertDrop:
	case kAKSAssertPromote:
	case kAKSAssertConsume:
	case kAKSPrewarm:
		return kIOReturnSuccess;

	case kAKSGetLockState:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = gAKSFlags;
		args->scalarOutputCount = 1;
		if (gAKSVerbose) {
			char procname[32] = "?";
			proc_selfname(procname, sizeof(procname));
			redwood_host_keep_add("aks: %s[%d] getLockState -> flags %#x", procname, proc_selfpid(), gAKSFlags);
		}
		return kIOReturnSuccess;

	case kAKSGetSystem:
	case kAKSGeneration:
		if (args->scalarOutputCount >= 1) {
			out[0] = 0;
			args->scalarOutputCount = 1;
		}
		return kIOReturnSuccess;

	case kAKSGetDeviceState:
	case kAKSGetExtendedState:
		if (gAKSVerbose) {
			char procname[32] = "?";
			proc_selfname(procname, sizeof(procname));
			redwood_host_keep_add("aks: %s[%d] getDeviceState sel %#x -> ss %#x sls %u", procname,
			    proc_selfpid(), selector, gAKSFlags, gAKSLockState);
		}
		return answer(args, der, deviceState(der));

	case kAKSGetConfiguration:
		return answer(args, der, configuration(der));

	case kAKSGetBagUUID:
		return answer(args, bagUUID, sizeof(bagUUID));

	case kAKSNotifyStateSet:
		gAKSNotifyState = true;
		return kIOReturnSuccess;

	case kAKSWrapKey: {
		uint8_t wrapped[8 + 64];
		size_t length = args->structureInputSize;

		if (args->structureInput == NULL || length == 0 || length > 64 || args->scalarInputCount < 2) {
			return kIOReturnBadArgument;
		}
		memcpy(wrapped, kWrapMark, sizeof(kWrapMark));
		wrapped[4] = (uint8_t)args->scalarInput[1];
		wrapped[5] = wrapped[6] = wrapped[7] = 0;
		memcpy(wrapped + 8, args->structureInput, length);
		wrapMix(wrapped + 8, length);
		if (args->scalarOutputCount >= 1) {
			out[0] = args->scalarInput[1];
			args->scalarOutputCount = 1;
		}
		return answer(args, wrapped, 8 + length);
	}

	case kAKSUnwrapKey: {
		uint8_t key[64];
		const uint8_t * wrapped = (const uint8_t *)args->structureInput;
		size_t length = args->structureInputSize;

		if (wrapped == NULL || length <= 8 || length > 8 + sizeof(key) || memcmp(wrapped, kWrapMark, sizeof(kWrapMark)) != 0) {
			return kIOReturnBadArgument;
		}
		memcpy(key, wrapped + 8, length - 8);
		wrapMix(key, length - 8);
		return answer(args, key, length - 8);
	}

	case kAKSNotifyStateIsSet:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = gAKSNotifyState;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	default:
		break;
	}

	if (selector < 256 && !(gAKSLogged[selector / 64] & (1ULL << (selector % 64)))) {
		char procname[32] = "?";

		gAKSLogged[selector / 64] |= 1ULL << (selector % 64);
		proc_selfname(procname, sizeof(procname));
		IOLog("MiniAppleKeyStore: %s[%d] selector 0x%x not implemented (scalars %u in, %u out; structure %u in, %u out)\n",
		    procname, proc_selfpid(), selector, args->scalarInputCount, args->scalarOutputCount, args->structureInputSize,
		    args->structureOutputSize);
	}

	if (gAKSProbe) {
		char procname[32] = "?";
		char head[49] = "";

		if (args->structureInput != NULL) {
			const uint8_t * b = (const uint8_t *)args->structureInput;
			uint32_t shown = args->structureInputSize < 24 ? args->structureInputSize : 24;

			for (uint32_t i = 0; i < shown; i++) {
				snprintf(head + 2 * i, sizeof(head) - 2 * i, "%02x", b[i]);
			}
		}
		proc_selfname(procname, sizeof(procname));
		redwood_host_keep_add("aks: aks_probe %s[%d] sel 0x%x scalars[%u]=%#llx,%#llx struct %u [%s] -> zeroed %u",
		    procname, proc_selfpid(), selector, args->scalarInputCount,
		    args->scalarInputCount > 0 ? args->scalarInput[0] : 0ull,
		    args->scalarInputCount > 1 ? args->scalarInput[1] : 0ull,
		    args->structureInputSize, head, args->structureOutputSize);
		for (uint32_t i = 0; i < args->scalarOutputCount; i++) {
			out[i] = 0;
		}
		if (args->structureOutput != NULL && args->structureOutputSize != 0) {
			memset(args->structureOutput, 0, args->structureOutputSize);
		}
		return kIOReturnSuccess;
	}
	return kIOReturnUnsupported;
}

void
MiniAppleKeyStoreStart(void)
{

	IOService * resources = IOService::getResourceService();
	AppleKeyStore * store;

	uint32_t flag = 0;

	PE_parse_boot_argn("aks_log", &gAKSLog, sizeof(gAKSLog));
	PE_parse_boot_argn("aks_keys", &gAKSKeys, sizeof(gAKSKeys));
	if (PE_parse_boot_argn("aks_probe", &flag, sizeof(flag)) && flag) {
		gAKSProbe = true;
	}
	flag = 0;
	if (PE_parse_boot_argn("aks_verbose", &flag, sizeof(flag)) && flag) {
		gAKSVerbose = true;
	}

	PE_parse_boot_argn("aks_flags", &gAKSFlags, sizeof(gAKSFlags));
	PE_parse_boot_argn("aks_lockstate", &gAKSLockState, sizeof(gAKSLockState));
	if (gAKSFlags != kAKSStateFlags || gAKSLockState != kAKSLockStateDisabled) {
		redwood_host_keep_add("aks: reporting state flags %#x, lock state %u (from boot-args)", gAKSFlags, gAKSLockState);
	}
	gAKSLock = IOLockAlloc();
	if (gAKSKeys) {

		IORegistryEntry * defaults = IORegistryEntry::fromPath("/defaults", gIODTPlane);
		OSData * yes = OSData::withBytes("\1\0\0\0", 4);

		if (defaults != NULL && yes != NULL) {
			defaults->setProperty("no-effaceable-storage", yes);
		} else {
			IOLog("aks: no /defaults in the device tree: keybagd will look for the effaceable storage\n");
		}
		OSSafeReleaseNULL(yes);
		OSSafeReleaseNULL(defaults);
	}
	store = OSTypeAlloc(AppleKeyStore);

	if (resources == NULL || store == NULL || !store->init() || !store->attach(resources)) {
		OSSafeReleaseNULL(store);
		IOLog("MiniAppleKeyStore: cannot create the service\n");
		return;
	}
	if (!store->start(resources)) {
		store->detach(resources);
	}
	store->release();
}
