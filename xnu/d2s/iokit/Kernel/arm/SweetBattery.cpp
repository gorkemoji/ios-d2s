/*
 * Built-in iOS battery bring-up service. Default: 100%, AC, not charging.
 * sweetbattery=1: read-only PM6150 polling every 30 seconds; voltage-derived
 * SOC is an UNCALIBRATED estimate, not a replacement for the Linux QG algo.
 * See report.md for binary evidence, register provenance and integration.
 */
#if defined(ARM64_BOARD_CONFIG_SWEET) || defined(ARM64_BOARD_CONFIG_A5XELTE)
#include <device/device_types.h> /* io_buf_ptr_t for private OSKext headers */
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm64/board_config.h>
#if defined(ARM64_BOARD_CONFIG_A5XELTE)
/* Galaxy S8 / Note 10+: Maxim fuel gauge (bsd/dev/a5xelte_touch.c). */
extern "C" int dreamlte_battery_read(unsigned *percent, unsigned *mv, int *ma,
    int *external, int *charging, int *full);
static inline int sweet_spmi_init(void) { return -1; }
static inline int sweet_spmi_read(unsigned, unsigned, uint8_t *) { return -1; }
#if defined(D2S)
#define SWEET_BAT_MAH 4300u
#else
#define SWEET_BAT_MAH 3000u
#endif
#else
/* bsd/dev/sweet_spmi.c */
extern "C" int sweet_spmi_init(void);
extern "C" int sweet_spmi_read(unsigned sid, unsigned addr, uint8_t *out);
#define SWEET_BAT_MAH 5020u
#endif

class SweetBattery : public IOPMPowerSource {
	OSDeclareDefaultStructors(SweetBattery);
public:
	bool init(OSDictionary *dictionary = NULL) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
private:
	IOWorkLoop *fLoop;
	IOTimerEventSource *fTimer;
	bool fTimerAdded, fRunning, fReal;
	int fLastMode;
	void putNumber(const char *key, UInt32 value);
	void putBool(const char *key, bool value);
	void publish(unsigned percent, unsigned mv, int ma, bool external,
	    bool capable, bool charging, bool full, bool measured, bool currentValid);
	void poll(void);
	static void timerFired(OSObject *owner, IOTimerEventSource *sender);
	static IOReturn stopPolling(OSObject *owner, void *, void *, void *, void *);
	static bool readWord(unsigned address, uint16_t *value);
	static unsigned estimatePercent(unsigned mv);
};
OSDefineMetaClassAndStructors(SweetBattery, IOPMPowerSource);

bool
SweetBattery::init(OSDictionary *dictionary)
{
	/* IOCatalogue calls init(dictionary). This XNU's IOPMPowerSource only
	 * overrides init(void): explicitly run it to allocate its PS dictionary
	 * and symbols, then copy the matching personality into the registry. */
	if (!IOPMPowerSource::init()) {
		return false;
	}
	fLoop = NULL;
	fTimer = NULL;
	fTimerAdded = fRunning = fReal = false;
	if (dictionary) {
		OSCollectionIterator *it = OSCollectionIterator::withCollection(dictionary);
		if (!it) {
			return false;
		}
		OSObject *object;
		bool ok = true;
		while ((object = it->getNextObject())) {
			const OSSymbol *key = OSDynamicCast(OSSymbol, object);
			if (!key || !setProperty(key, dictionary->getObject(key))) {
				ok = false;
				break;
			}
		}
		it->release();
		if (!ok) {
			return false;
		}
	}
	fLastMode = -1;
	return true;
}

void
SweetBattery::putNumber(const char *key, UInt32 value)
{
	const OSSymbol *symbol = OSSymbol::withCString(key);
	OSNumber *number = OSNumber::withNumber(value, 32);
	if (symbol && number) {
		setPSProperty(symbol, number);
	}
	OSSafeReleaseNULL(number);
	OSSafeReleaseNULL(symbol);
}

void
SweetBattery::putBool(const char *key, bool value)
{
	const OSSymbol *symbol = OSSymbol::withCString(key);
	if (symbol) {
		setPSProperty(symbol, value ? kOSBooleanTrue : kOSBooleanFalse);
		symbol->release();
	}
}

void
SweetBattery::publish(unsigned percent, unsigned mv, int ma, bool external,
    bool capable, bool charging, bool full, bool measured, bool currentValid)
{
	/* Use consistent mAh units (DT nominal=5020). powerd computes C*100/M. */
	const unsigned capacity = (SWEET_BAT_MAH * percent + 50u) / 100u;
	setBatteryInstalled(true);
#if defined(D2S)
	setCurrentCapacity(percent);
	setMaxCapacity(100);
#else
	setCurrentCapacity(capacity);
	setMaxCapacity(SWEET_BAT_MAH);
#endif
	setExternalConnected(external);
	setExternalChargeCapable(capable);
	setIsCharging(charging);
	setAtWarnLevel(false);
	/* An uncalibrated voltage curve must not assert a critical shutdown. */
	setAtCriticalLevel(false);
	setVoltage(mv);
	setAmperage(ma);
	setTimeRemaining(-1); /* Unknown; never publish zero minutes on error. */
#if defined(D2S)
	setCycleCount(1);
#else
	setCycleCount(0);     /* Placeholder: cycle learning is not implemented. */
#endif
	putBool("FullyCharged", full);
	putBool("AppleRawExternalConnected", external);
	putNumber("AppleRawCurrentCapacity", capacity);
	putNumber("AppleRawMaxCapacity", SWEET_BAT_MAH);
	putNumber("DesignCapacity", SWEET_BAT_MAH);
#if defined(D2S)
	putNumber("NominalChargeCapacity", SWEET_BAT_MAH);
	putNumber("MaximumCapacityPercent", 100);
	{
		const OSSymbol *serKey = OSSymbol::withCString("Serial");
		OSString *serVal = OSString::withCString("D2S4300MAH01");
		if (serKey && serVal) {
			setPSProperty(serKey, serVal);
		}
		OSSafeReleaseNULL(serVal);
		OSSafeReleaseNULL(serKey);
	}
	{
		const OSSymbol *bdKey = OSSymbol::withCString("BatteryData");
		OSDictionary *bd = OSDictionary::withCapacity(9);
		if (bdKey && bd) {
			const char *bkeys[] = {"DesignCapacity", "NominalChargeCapacity",
			    "CycleCount", "ManufactureDate", "ChemID", "StateOfCharge", "Voltage"};
			/* SMBus 16-bit packed date: 2020-06-15 -> ((2020-1980)<<9)|(6<<5)|15 = 20687 */
			UInt32 bvals[] = {SWEET_BAT_MAH, SWEET_BAT_MAH, 1, 20687u, 0x100u, percent, mv};
			for (unsigned i = 0; i < sizeof(bvals) / sizeof(bvals[0]); ++i) {
				OSNumber *num = OSNumber::withNumber(bvals[i], 32);
				if (num) {
					bd->setObject(bkeys[i], num);
					num->release();
				}
			}
			OSString *bser = OSString::withCString("D2S4300MAH01");
			if (bser) {
				bd->setObject("Serial", bser);
				bd->setObject("BatterySerialNumber", bser);
				bser->release();
			}
			setPSProperty(bdKey, bd);
		}
		OSSafeReleaseNULL(bd);
		OSSafeReleaseNULL(bdKey);
	}
	if (external) {
		const OSSymbol *adKey = OSSymbol::withCString(kIOPMPSAdapterDetailsKey);
		OSDictionary *ad = OSDictionary::withCapacity(5);
		if (adKey && ad) {
			struct { const char *k; UInt32 v; } afields[] = {
				{ kIOPMPSAdapterDetailsWattsKey, 15u },
				{ kIOPMPSAdapterDetailsAmperageKey, 3000u },
				{ kIOPMPSAdapterDetailsVoltage, 5000u },
				{ kIOPMPSAdapterDetailsFamilyKey, 0xe000400au },
			};
			for (unsigned i = 0; i < sizeof(afields) / sizeof(afields[0]); ++i) {
				OSNumber *num = OSNumber::withNumber(afields[i].v, 32);
				if (num) {
					ad->setObject(afields[i].k, num);
					num->release();
				}
			}
			ad->setObject("IsWireless", kOSBooleanFalse);
			setPSProperty(adKey, ad);
		}
		OSSafeReleaseNULL(ad);
		OSSafeReleaseNULL(adKey);
	}
#endif
	putNumber("InstantAmperage", (UInt32)ma);
	/* iOS battery convention: centidegrees C; fixed 25 C, NOT measured. */
	putNumber("Temperature", 2500);
	putBool("SweetBatteryHardwareSampleValid", measured);
	putBool("SweetBatteryCurrentValid", currentValid);
	putBool("SweetBatterySOCEstimated", measured);
	putBool("SweetBatteryTemperatureEstimated", true);
	putBool("SweetBatteryFallback", !measured);
	putNumber("SweetBatteryPercent", percent);

	/* IOPMCopyBatteryInfo's per-source compatibility dictionary. */
	OSDictionary *legacy = OSDictionary::withCapacity(7);
	if (legacy) {
		const char *keys[] = {kIOBatteryCurrentChargeKey, kIOBatteryCapacityKey,
		    kIOBatteryVoltageKey, kIOBatteryAmperageKey, kIOBatteryCycleCountKey,
		    kIOBatteryFlagsKey};
		UInt32 values[] = {capacity, SWEET_BAT_MAH, mv, (UInt32)ma, 0,
		    (UInt32)(kIOBatteryInstalled | (external ? kIOBatteryChargerConnect : 0) |
		    (charging ? kIOBatteryCharge : 0))};
		for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
			OSNumber *number = OSNumber::withNumber(values[i], 32);
			if (number) {
				legacy->setObject(keys[i], number);
				number->release();
			}
		}
		setLegacyIOBatteryInfo(legacy);
		legacy->release();
	}
	updateStatus(); /* Flush PS properties and send 0xe0024100 on change. */
	int mode = measured ? 1 : 0;
	if (mode != fLastMode) {
		IOLog("SWEET BATTERY: %s, %u%% %umV external=%d charging=%d\n",
		    measured ? "fuel gauge" : "static fallback",
		    percent, mv, external, charging);
		fLastMode = mode;
	}
}

/* Keep the proven single-byte observer command. Read two matching whole
 * words to reject most torn ADC samples without writing the QG HOLD bit.
 * This is a bounded consistency check, not a hardware snapshot guarantee. */
bool
SweetBattery::readWord(unsigned address, uint16_t *value)
{
	uint16_t previous = 0;
	for (unsigned attempt = 0; attempt < 4; ++attempt) {
		uint8_t lo, hi;
		if (sweet_spmi_read(0, address, &lo) ||
		    sweet_spmi_read(0, address + 1, &hi)) {
			return false;
		}
		uint16_t next = (uint16_t)((unsigned)lo | ((unsigned)hi << 8));
		if (attempt && next == previous) {
			*value = next;
			return true;
		}
		previous = next;
	}
	return false;
}

unsigned
SweetBattery::estimatePercent(unsigned mv)
{
	/* Generic single-cell curve, intentionally NOT advertised as QG SOC.
	 * Load sag, temperature, aging and charging introduce large errors. */
	static const unsigned volts[] = {3400, 3500, 3600, 3700, 3800, 3900,
	    4000, 4100, 4200, 4350};
	static const unsigned soc[] = {1, 5, 10, 20, 40, 60, 75, 85, 93, 100};
	if (mv <= volts[0]) {
		return soc[0];
	}
	for (unsigned i = 1; i < sizeof(volts) / sizeof(volts[0]); ++i) {
		if (mv < volts[i]) {
			return soc[i - 1] + (mv - volts[i - 1]) * (soc[i] - soc[i - 1]) /
			       (volts[i] - volts[i - 1]);
		}
	}
	return 100;
}

void
SweetBattery::poll(void)
{
#if defined(ARM64_BOARD_CONFIG_A5XELTE)
	unsigned pct = 0, s8mv = 0;
	int s8ma = 0, ext = 0, chg = 0, full = 0;
	if (fReal && dreamlte_battery_read(&pct, &s8mv, &s8ma, &ext, &chg, &full) == 0) {
		publish(full ? 100 : pct, s8mv, s8ma, ext != 0, ext != 0, chg != 0, full != 0, true, true);
	} else {
		publish(100, 4200, 0, true, true, false, true, false, false);
	}
#else
	uint8_t type, present, usb, path, charger, error, temperature;
	uint16_t rawVoltage;
	bool valid = fReal &&
	    !sweet_spmi_read(0, 0x4804, &type) && type == 0x0d &&
	    !sweet_spmi_read(0, 0x4808, &present) && (present & 1u) &&
	    readWord(0x48c0, &rawVoltage) && rawVoltage != 0x8000 &&
	    !sweet_spmi_read(0, 0x1310, &usb) &&
	    !sweet_spmi_read(0, 0x110b, &path) &&
	    !sweet_spmi_read(0, 0x1006, &charger) &&
	    !sweet_spmi_read(0, 0x1007, &error) &&
	    !sweet_spmi_read(0, 0x100d, &temperature);
	unsigned mv = valid ? (unsigned)(((uint64_t)rawVoltage * 194637u) / 1000000u) : 0;
	/* Zero, reset, floating, or implausible data cannot become 0% battery. */
	valid = valid && mv >= 2800 && mv <= 4600;
	if (!valid) {
		publish(100, 4200, 0, true, true, false, true, false, false);
		return;
	}
	bool external = (usb & 0x10u) != 0;
	bool capable = external && (path & 0x10u) && (path & 1u) && !(path & 0x40u);
	unsigned state = charger & 7u;
	bool charging = capable && state >= 1 && state <= 4 &&
	    !(error & 2u) && !(temperature & 0x0cu);
	/* Inhibit (0) does not by itself establish full capacity. */
	bool full = external && state == 5 && !(error & 2u);
	int ma = 0;
	uint8_t subtype;
	uint16_t rawCurrent;
	bool currentValid = !sweet_spmi_read(0, 0x4805, &subtype) &&
	    (subtype == 3 || subtype == 4) && readWord(0x48c2, &rawCurrent) &&
	    rawCurrent != 0x8000;
	if (currentValid) {
		int signedRaw = (rawCurrent & 0x8000u) ? (int)rawCurrent - 65536 : (int)rawCurrent;
		/* Linux: negative=charging; IOPMPowerSource: positive=charging, mA. */
		ma = (int)(-((int64_t)signedRaw * (subtype == 3 ? 152588 : 305176)) / 1000000);
	}
	publish(full ? 100 : estimatePercent(mv), mv, ma, external, capable,
	    charging, full, true, currentValid);
#endif
}

void
SweetBattery::timerFired(OSObject *owner, IOTimerEventSource *sender)
{
	SweetBattery *self = OSDynamicCast(SweetBattery, owner);
	if (self && self->fRunning) {
		self->poll();
		sender->setTimeoutMS(5000);
	}
}

bool
SweetBattery::start(IOService *provider)
{
	if (!IOPMPowerSource::start(provider)) {
		return false;
	}
#if defined(D2S)
	{
		static const char d2s_serial[] = "F2LVP001JCLH";
		IOService *plat = IOService::getPlatform();
		IOService *targets[2] = { plat, plat ? plat->getProvider() : NULL };
		for (int ti = 0; ti < 2; ti++) {
			IOService *t = targets[ti];
			if (!t) {
				continue;
			}
			if (!t->getProperty("IOPlatformSerialNumber")) {
				OSString *sn = OSString::withCString(d2s_serial);
				if (sn) {
					t->setProperty("IOPlatformSerialNumber", sn);
					sn->release();
				}
			}
			if (!t->getProperty("serial-number")) {
				OSData *sd = OSData::withBytes(d2s_serial, sizeof(d2s_serial));
				if (sd) {
					t->setProperty("serial-number", sd);
					sd->release();
				}
			}
		}
	}
#endif
#if defined(ARM64_BOARD_CONFIG_A5XELTE)
	int real = 1;
#else
	int real = 0;
#endif
	(void)PE_parse_boot_argn("sweetbattery", &real, sizeof(real));
#if defined(ARM64_BOARD_CONFIG_A5XELTE)
	fReal = real == 1;
#else
	fReal = real == 1 && sweet_spmi_init() == 0;
#endif
	/* Publish a complete source BEFORE registerService wakes powerd. */
	poll();
	if (fReal) {
		fLoop = IOWorkLoop::workLoop();
		fTimer = IOTimerEventSource::timerEventSource(this, &SweetBattery::timerFired);
		if (fLoop && fTimer && fLoop->addEventSource(fTimer) == kIOReturnSuccess) {
			fTimerAdded = true;
			fRunning = true;
			fTimer->setTimeoutMS(5000);
		} else {
			fReal = false;
			poll();
			IOLog("SWEET BATTERY: timer unavailable; static fallback\n");
		}
	}
	registerService();
	return true;
}

void
SweetBattery::stop(IOService *provider)
{
	if (fLoop && fTimerAdded) {
		/* Serialize against a running timer callback, including rearming. */
		(void)fLoop->runAction(&SweetBattery::stopPolling, this);
		fLoop->removeEventSource(fTimer);
		fTimerAdded = false;
	}
	IOPMPowerSource::stop(provider);
}

IOReturn
SweetBattery::stopPolling(OSObject *owner, void *, void *, void *, void *)
{
	SweetBattery *self = OSDynamicCast(SweetBattery, owner);
	if (!self) {
		return kIOReturnBadArgument;
	}
	self->fRunning = false;
	self->fTimer->cancelTimeout();
	self->fTimer->disable();
	return kIOReturnSuccess;
}

void
SweetBattery::free(void)
{
	OSSafeReleaseNULL(fTimer);
	OSSafeReleaseNULL(fLoop);
	IOPMPowerSource::free();
}

#if defined(D2S)
/* Native lockdown cable notifications for the D2S DWC3 USB mux transport. */
class AppleUSBDeviceMux : public IOService {
	OSDeclareDefaultStructors(AppleUSBDeviceMux);
};
OSDefineMetaClassAndStructors(AppleUSBDeviceMux, IOService);

class IOUSBDeviceInterface : public IOService {
	OSDeclareDefaultStructors(IOUSBDeviceInterface);
};
OSDefineMetaClassAndStructors(IOUSBDeviceInterface, IOService);

static AppleUSBDeviceMux *d2sMuxService;
static IOUSBDeviceInterface *d2sMuxInterface;

extern "C" void d2s_usbmux_notify(bool up);
void
d2s_usbmux_notify(bool up)
{
	if (!d2sMuxService && up) {
		IOService *provider = IOService::getResourceService();
		if (!provider) {
			return;
		}
		d2sMuxService = OSTypeAlloc(AppleUSBDeviceMux);
		if (!d2sMuxService || !d2sMuxService->init() || !d2sMuxService->attach(provider) ||
		    !d2sMuxService->start(provider)) {
			OSSafeReleaseNULL(d2sMuxService);
			return;
		}
		d2sMuxService->setName("AppleUSBDeviceMux");
		d2sMuxService->registerService();
		d2sMuxInterface = OSTypeAlloc(IOUSBDeviceInterface);
		if (!d2sMuxInterface || !d2sMuxInterface->init() || !d2sMuxInterface->attach(provider) ||
		    !d2sMuxInterface->start(provider)) {
			OSSafeReleaseNULL(d2sMuxInterface);
			return;
		}
		d2sMuxInterface->setName("D2SUSBMuxInterface");
		d2sMuxInterface->setProperty("USBDeviceFunction", "AppleUSBMux");
		d2sMuxInterface->setProperty("IsActive", up);
		d2sMuxInterface->registerService();
	}
	if (d2sMuxInterface) {
		d2sMuxInterface->setProperty("IsActive", up);
	}
	if (d2sMuxService) {
		d2sMuxService->messageClients(0xe3ff8201, (void *)(uintptr_t)(up ? 1 : 0));
	}
	IOLog("D2S USBMUX: native cable state %s\n", up ? "active" : "inactive");
}

/* MicroSD external disk in IOKit so userfsd / Files can discover disk9 / disk9s1. */
class IOBlockStorageDevice : public IOService {
	OSDeclareDefaultStructors(IOBlockStorageDevice);
};
OSDefineMetaClassAndStructors(IOBlockStorageDevice, IOService);

class IOMedia : public IOService {
	OSDeclareDefaultStructors(IOMedia);
};
OSDefineMetaClassAndStructors(IOMedia, IOService);

static void
d2s_set_num(IOService *s, const char *key, uint64_t v, unsigned bits)
{
	OSNumber *n = OSNumber::withNumber(v, bits);
	if (n != NULL) {
		s->setProperty(key, n);
		n->release();
	}
}

static IOMedia *
d2s_make_media(IOService *parent, const char *bsd, unsigned unit, int major, int minor,
    uint64_t base, uint64_t bytes, bool whole, const char *content, bool writable)
{
	IOMedia *m = new IOMedia;
	if (m == NULL || !m->init()) {
		OSSafeReleaseNULL(m);
		return NULL;
	}
	m->setProperty("BSD Name", bsd);
	d2s_set_num(m, "BSD Unit", unit, 32);
	d2s_set_num(m, "BSD Major", (uint64_t)major, 32);
	d2s_set_num(m, "BSD Minor", (uint64_t)minor, 32);
	d2s_set_num(m, "Size", bytes, 64);
	d2s_set_num(m, "Base", base, 64);
	d2s_set_num(m, "Preferred Block Size", 512, 64);
	m->setProperty("Whole", whole ? kOSBooleanTrue : kOSBooleanFalse);
	m->setProperty("Leaf", whole ? kOSBooleanFalse : kOSBooleanTrue);
	m->setProperty("Writable", writable ? kOSBooleanTrue : kOSBooleanFalse);
	m->setProperty("Removable", kOSBooleanTrue);
	m->setProperty("Ejectable", kOSBooleanTrue);
	m->setProperty("Open", kOSBooleanFalse);
	m->setProperty("Content", content);
	m->setProperty("Content Hint", content);
	if (!whole) {
		d2s_set_num(m, "Partition ID", 1, 32);
	}
	if (!m->attach(parent)) {
		m->release();
		return NULL;
	}
	return m;
}

extern "C" int d2s_sdmedia_publish(unsigned unit, int major, uint64_t whole_blocks,
    uint64_t part_start, uint64_t part_blocks, unsigned part_type, int writable);
int
d2s_sdmedia_publish(unsigned unit, int major, uint64_t whole_blocks,
    uint64_t part_start, uint64_t part_blocks, unsigned part_type, int writable)
{
	IOBlockStorageDevice *dev = new IOBlockStorageDevice;
	OSDictionary *pc = OSDictionary::withCapacity(2);
	OSDictionary *dc = OSDictionary::withCapacity(3);
	IOMedia *whole = NULL, *part = NULL;
	char name[16], pname[16];
	const char *ptype;

	if (dev == NULL || pc == NULL || dc == NULL || !dev->init()) {
		OSSafeReleaseNULL(pc);
		OSSafeReleaseNULL(dc);
		OSSafeReleaseNULL(dev);
		return -1;
	}
	OSString *s_sata = OSString::withCString("SATA");
	OSString *s_ext = OSString::withCString("External");
	if (s_sata) { pc->setObject("Physical Interconnect", s_sata); s_sata->release(); }
	if (s_ext)  { pc->setObject("Physical Interconnect Location", s_ext); s_ext->release(); }
	dev->setProperty("Protocol Characteristics", pc);
	dev->setProperty("Physical Interconnect Location", "External");

	OSString *s_prod = OSString::withCString("SD Card");
	OSString *s_vend = OSString::withCString("microSD");
	OSString *s_med  = OSString::withCString("Solid State");
	if (s_prod) { dc->setObject("Product Name", s_prod); s_prod->release(); }
	if (s_vend) { dc->setObject("Vendor Name", s_vend); s_vend->release(); }
	if (s_med)  { dc->setObject("Medium Type", s_med); s_med->release(); }
	dev->setProperty("Device Characteristics", dc);
	dev->setProperty("removable", kOSBooleanTrue);
	pc->release();
	dc->release();

	IOService *res = IOService::getResourceService();
	if (!res || !dev->attach(res)) {
		dev->release();
		return -1;
	}
	dev->registerService();

	ptype = part_type == 0x07 ? "Windows_NTFS" :
	    (part_type == 0x0b || part_type == 0x0c) ? "DOS_FAT_32" :
	    (part_type == 0x06 || part_type == 0x0e) ? "DOS_FAT_16" : "Windows_NTFS";
	snprintf(name, sizeof(name), "disk%u", unit);
	snprintf(pname, sizeof(pname), "disk%us1", unit);
	whole = d2s_make_media(dev, name, unit, major, 0, 0, whole_blocks * 512ULL,
	    true, "FDisk_partition_scheme", false);
	if (whole == NULL) {
		return -1;
	}
	whole->registerService();
	part = d2s_make_media(whole, pname, unit, major, 1, part_start * 512ULL,
	    part_blocks * 512ULL, false, ptype, writable != 0);
	if (part == NULL) {
		return -1;
	}
	part->registerService();
	IOLog("D2S SD: IOKit %s (%llu MiB) and %s (%s, %llu MiB) published\n",
	    name, whole_blocks / 2048ULL, pname, ptype, part_blocks / 2048ULL);
	return 0;
}
#endif /* D2S */
#endif /* ARM64_BOARD_CONFIG_SWEET */
