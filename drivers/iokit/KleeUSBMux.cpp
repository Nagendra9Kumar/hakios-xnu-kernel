/*
 * The USB mux's presence in IOKit, as lockdownd looks for it. On an iPhone IOUSBDeviceFamily makes an
 * IOUSBDeviceInterface for each function on the port, and lockdownd learns that a computer is there from them: its
 * detect_connected_usb_host (and a matching notification) takes every IOUSBDeviceInterface, and one whose
 * USBDeviceFunction is "AppleUSBMux" (or "PTP") with IsActive true means a host on the cable -- usb_host_connected,
 * in mux mode for AppleUSBMux (read from its code: IOServiceGetMatchingServices, IORegistryEntryCreateCFProperties,
 * CFEqual against those constants and kCFBooleanTrue). Without one it refused to ask the user to trust a computer:
 * "ask_user_to_trust: USB or proxy host no longer connected", and the pairing failed with InvalidHostID. An
 * AppleUSBDeviceMux (the mux kext's own class, which lockdownd also names) is published with it.
 *
 * The mux itself is hakios.akita_usb.c and hakios.akita_usbmux.c; this is only its presence in IOKit: published under
 * the platform expert when the host configures the mux interface (SET_CONFIGURATION 1), terminated when it goes
 * (deconfigured, reset, disconnected). Nothing opens it.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSString.h>

extern "C" void klee_usbmux_iokit(int connected);
extern "C" int klee_usbmux_iokit_published(void);
extern "C" void darwin_tl(const char *fmt, ...) __printflike(1, 2);
#define KLEE_MUX_LOG(...) darwin_tl(__VA_ARGS__)

class AppleUSBDeviceMux : public IOService
{
	OSDeclareDefaultStructors(AppleUSBDeviceMux);
};

OSDefineMetaClassAndStructors(AppleUSBDeviceMux, IOService);

class IOUSBDeviceInterface : public IOService
{
	OSDeclareDefaultStructors(IOUSBDeviceInterface);
};

OSDefineMetaClassAndStructors(IOUSBDeviceInterface, IOService);

static AppleUSBDeviceMux * mux;
static IOUSBDeviceInterface * interface;

/* a service of ours under the platform expert, registered; NULL if it could not be */
template <class T>
static T *
publish(IOService * platform, bool active)
{
	T * made = OSTypeAlloc(T);

	if (made == NULL || !made->init()) {
		KLEE_MUX_LOG("klee usbmux: publish init failed\n");
		OSSafeReleaseNULL(made);
		return NULL;
	}
	made->setProperty("HakiosUSBMux", "devices/klee/drivers/usb");
	made->setProperty("USBDeviceFunction", "AppleUSBMux");
	made->setProperty("IsActive", active);
	if (!made->attach(platform)) {
		KLEE_MUX_LOG("klee usbmux: publish attach failed\n");
		made->release();
		return NULL;
	}
	if (!made->start(platform)) {
		KLEE_MUX_LOG("klee usbmux: publish start failed\n");
		made->detach(platform);
		made->release();
		return NULL;
	}
	made->registerService();
	return made;
}

int
klee_usbmux_iokit_published(void)
{
	return interface != NULL ? 1 : 0;
}

/* from the USB driver's poll thread, when the host configures the mux interface (1) or is gone (0) */
void
klee_usbmux_iokit(int connected)
{
	IOService * platform = IOService::getPlatform();

	if (connected && interface == NULL) {
		if (platform == NULL) {
			static int said_null;
			if (!said_null) {
				said_null = 1;
				KLEE_MUX_LOG("klee usbmux: IOService::getPlatform() is NULL; will retry\n");
			}
			return;
		}
		mux = publish<AppleUSBDeviceMux>(platform, true);
		interface = publish<IOUSBDeviceInterface>(platform, true);
		KLEE_MUX_LOG("klee usbmux: IOUSBDeviceInterface (AppleUSBMux, active)%s published: a host is on the cable\n",
		    mux ? " and AppleUSBDeviceMux" : "");
	} else if (!connected && interface != NULL) {
		IOUSBDeviceInterface * gone = interface;

		interface = NULL;
		gone->terminate();
		gone->release();
		if (mux != NULL) {
			AppleUSBDeviceMux * m = mux;

			mux = NULL;
			m->terminate();
			m->release();
		}
		KLEE_MUX_LOG("klee usbmux: IOUSBDeviceInterface terminated: the host is gone\n");
	}
}
