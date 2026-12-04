/*
 * AppleMobileFileIntegrity: the IOKit service launchd_cache_loader asks before it sends a dyld shared cache
 * to launchd (its IOServiceGetMatchingService("AppleMobileFileIntegrity"), then IOServiceOpen with type 0,
 * then IOConnectCallMethod with selector 6 and the code directory hash of the program the cache is for).
 * Selector 6 answers 0 when the hash is trusted, and 0xe00002f0 ("not in trust cache") when it is not.
 *
 * TEST KERNEL ONLY: every hash is answered "trusted", so the loader sends its shared cache to launchd.
 * (With "not in trust cache" the loader exits with an error and launchd panics on it.) This turns off the
 * check the trust cache makes; it is not for a kernel that anyone else runs.
 * Anything else on selector 6 is unsupported.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>

#define AMFI_SELECTOR_CDHASH_TRUSTED    6

class AppleMobileFileIntegrity : public IOService
{
	OSDeclareDefaultStructors(AppleMobileFileIntegrity);

public:
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};

class AppleMobileFileIntegrityUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(AppleMobileFileIntegrityUserClient);

public:
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleMobileFileIntegrity, IOService);
OSDefineMetaClassAndStructors(AppleMobileFileIntegrityUserClient, IOUserClient);

static AppleMobileFileIntegrity *amfi_service;

IOReturn
AppleMobileFileIntegrity::newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler)
{
	AppleMobileFileIntegrityUserClient *client = OSTypeAlloc(AppleMobileFileIntegrityUserClient);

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
AppleMobileFileIntegrityUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
	(void)arguments;
	(void)dispatch;
	(void)target;
	(void)reference;
	if (selector == AMFI_SELECTOR_CDHASH_TRUSTED) {
		return kIOReturnSuccess;        /* test kernel: trusted (see above) */
	}
	return kIOReturnUnsupported;
}

/* Published once, at the drivers' start: the service launchd_cache_loader matches by class name. */
extern "C" void
hakios_amfi_init(void)
{
	AppleMobileFileIntegrity *made;
	IOService *platform;

	if (amfi_service != NULL) {
		return;
	}
	made = OSTypeAlloc(AppleMobileFileIntegrity);
	if ((platform = IOService::getPlatform()) == NULL || made == NULL || !made->init()) {
		OSSafeReleaseNULL(made);
		IOLog("AppleMobileFileIntegrity: cannot be made: launchd_cache_loader will not find AMFI\n");
		return;
	}
	if (!made->attach(platform)) {
		made->release();
		return;
	}
	made->setName("AppleMobileFileIntegrity");
	if (!made->start(platform)) {
		made->detach(platform);
		made->release();
		return;
	}
	made->registerService();
	amfi_service = made;
	IOLog("AppleMobileFileIntegrity: registered (no trust cache: every hash is not in it)\n");
}
