/*
 * AppleEffaceableStorage: a stand-in for the IOKit service keybagd and usermanagerd use for the effaceable keys of
 * data protection (the Secure Enclave keeps them on a real phone; this phone has no Secure Enclave, so these are kept
 * here, in memory, for one boot).
 *
 * keybagd's calls (read from the disassembly of its manager at 0x10001b7d4 and its loader at 0x1000050e8):
 *   selector 6  write: scalar input [index]; structure input of 52 bytes (a 32-bit generation, a 16-byte tag, a
 *               32-byte key). Stored under the index. Returns success.
 *   selector 5  read:  scalar input [index]; structure output of up to 52 bytes. Returns the record, or
 *               kIOReturnNotFound (0xe00002f0) when the index has none: keybagd then creates the keys (first boot).
 *   selector 7  erase: scalar input [index]. Clears the index.
 *
 * TEST ONLY. The keys are random per boot and not protected by anything but this kernel's memory. Nothing here
 * persists, and a build anyone else runs must not have this service. Index range: 0..15.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>

#define EFFACEABLE_RECORD_SIZE          52
#define EFFACEABLE_SLOTS                16
#define EFFACEABLE_NOT_FOUND            0xe00002f0      /* kIOReturnNotFound */
#define EFFACEABLE_SELECTOR_READ        5
#define EFFACEABLE_SELECTOR_WRITE       6
#define EFFACEABLE_SELECTOR_ERASE       7

class AppleEffaceableStorage : public IOService
{
	OSDeclareDefaultStructors(AppleEffaceableStorage);

public:
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};

class AppleEffaceableStorageUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(AppleEffaceableStorageUserClient);

public:
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleEffaceableStorage, IOService);
OSDefineMetaClassAndStructors(AppleEffaceableStorageUserClient, IOUserClient);

/* the records, in memory: one slot per index; a slot with no record is not valid */
static uint8_t effaceable_records[EFFACEABLE_SLOTS][EFFACEABLE_RECORD_SIZE];
static bool effaceable_valid[EFFACEABLE_SLOTS];
static AppleEffaceableStorage *effaceable_service;

IOReturn
AppleEffaceableStorage::newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler)
{
	AppleEffaceableStorageUserClient *client = OSTypeAlloc(AppleEffaceableStorageUserClient);

	if (client == NULL) {
		return kIOReturnNoMemory;
	}
	if (!client->initWithTask(owningTask, securityID, type) || !client->attach(this) || !client->start(this)) {
		client->release();
		return kIOReturnError;
	}
	*handler = client;
	return kIOReturnSuccess;
}

IOReturn
AppleEffaceableStorageUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
	uint64_t index;

	(void)dispatch;
	(void)target;
	(void)reference;
	if (arguments == NULL || arguments->scalarInputCount < 1 || arguments->scalarInput == NULL) {
		return kIOReturnBadArgument;
	}
	index = arguments->scalarInput[0];
	if (index >= EFFACEABLE_SLOTS) {
		return kIOReturnBadArgument;
	}
	switch (selector) {
	case EFFACEABLE_SELECTOR_WRITE:
		if (arguments->structureInput == NULL || arguments->structureInputSize != EFFACEABLE_RECORD_SIZE) {
			return kIOReturnBadArgument;
		}
		memcpy(effaceable_records[index], arguments->structureInput, EFFACEABLE_RECORD_SIZE);
		effaceable_valid[index] = true;
		return kIOReturnSuccess;

	case EFFACEABLE_SELECTOR_READ:
		if (!effaceable_valid[index]) {
			return EFFACEABLE_NOT_FOUND;
		}
		if (arguments->structureOutput == NULL || arguments->structureOutputSize < EFFACEABLE_RECORD_SIZE) {
			return kIOReturnBadArgument;
		}
		memcpy(arguments->structureOutput, effaceable_records[index], EFFACEABLE_RECORD_SIZE);
		arguments->structureOutputSize = EFFACEABLE_RECORD_SIZE;
		return kIOReturnSuccess;

	case EFFACEABLE_SELECTOR_ERASE:
		memset(effaceable_records[index], 0, EFFACEABLE_RECORD_SIZE);
		effaceable_valid[index] = false;
		return kIOReturnSuccess;

	default:
		return kIOReturnUnsupported;
	}
}

/* Published once, at the drivers' start: the service keybagd and usermanagerd match by class name. */
extern "C" void
hakios_effaceable_init(void)
{
	AppleEffaceableStorage *made;
	IOService *platform;

	if (effaceable_service != NULL) {
		return;
	}
	made = OSTypeAlloc(AppleEffaceableStorage);
	if ((platform = IOService::getPlatform()) == NULL || made == NULL || !made->init()) {
		OSSafeReleaseNULL(made);
		IOLog("AppleEffaceableStorage: cannot be made: keybagd will find no effaceable storage\n");
		return;
	}
	if (!made->attach(platform)) {
		made->release();
		return;
	}
	made->setName("AppleEffaceableStorage");
	if (!made->start(platform)) {
		made->detach(platform);
		made->release();
		return;
	}
	made->registerService();
	effaceable_service = made;
	IOLog("AppleEffaceableStorage: registered (test only: records in memory, not protected)\n");
}
