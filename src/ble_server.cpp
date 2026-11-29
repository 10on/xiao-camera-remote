#include "ble_server.h"

#include "hub_link.h"
#include "devices/phone_device.h"

BleServer bleServer;

void BleServer::begin() {
	if (_server) return;

	// HID report characteristics require an encrypted link. No-input/output
	// pairing gives the phone a standard "pair" confirmation and keeps the
	// bond in NimBLE storage for automatic reconnection after reboot. DVH
	// Hub characteristics have no security flags, so the receiver never pairs.
	NimBLEDevice::setSecurityIOCap(BLE_HS_IO_NO_INPUT_OUTPUT);
	NimBLEDevice::setSecurityAuth(true, false, true);

	_server = NimBLEDevice::createServer();
	_server->setCallbacks(this, false);
	_server->advertiseOnDisconnect(false); // tick() decides

	PhoneHub::setupHid(_server);
	hubLink.setup(_server);

	NimBLEDevice::getScan()->stop(); // belt and braces — see #557 above
	_server->start();

	// One legacy advertisement for phones and the receiver (extended sets
	// went out at very low power on the S3).
	// Primary packet: flags(3) + appearance(4) + HID 0x1812(4) + Hub
	// 128-bit UUID(18) = 29 of 31 bytes. The name goes to the scan response
	// (enableScanResponse() must come before setName() for that).
	NimBLEAdvertising *adv = NimBLEDevice::getAdvertising();
	adv->enableScanResponse(true);
	adv->setName("XIAO Camera Remote");
	adv->setAppearance(HID_KEYBOARD);
	adv->addServiceUUID(NimBLEUUID(static_cast<uint16_t>(0x1812)));
	adv->addServiceUUID(NimBLEUUID(HubLink::kServiceUuid));
}

// Hook in NimBLE's Security Manager (scripts/patch_nimble.py), called under
// the host lock on a Pairing Request. Pairing is open only while a slot of
// the running rig waits for a new phone. Bonded phones re-encrypt with their
// keys (no Pairing Request). Closed in hub mode: the receiver holds the
// phones then. The receiver itself never pairs.
extern "C" int ble_sm_app_allow_pairing(uint16_t connHandle, const ble_addr_t *) {
	bool open = PhoneHub::pairingOpen();
	if (!open) Serial.printf("[srv] pairing refused on conn %u\n", connHandle);
	return open;
}

void BleServer::tick() {
	if (!_server) return;
	NimBLEAdvertising *adv = NimBLEDevice::getAdvertising();
	// Always discoverable for the receiver while it isn't linked; in hub
	// mode the receiver calls the phones, so the remote stays silent.
	bool want = !hubLink.receiverConnected() || (!hubLink.hubMode() && PhoneHub::wantsAdvertising());
	if (want && !adv->isAdvertising()) {
		bool ok = adv->start();
		static uint32_t lastFailLogMs = 0;
		if (!ok && millis() - lastFailLogMs > 5000) {
			lastFailLogMs = millis();
			Serial.printf("[adv] start FAILED (%u peers)\n", (unsigned)_server->getConnectedCount());
		}
	} else if (!want && adv->isAdvertising()) {
		adv->stop();
	}

	// State log on change (diagnostics: "phone can't see the remote").
	static int lastSig = -1;
	int sig = (want ? 1 : 0) | (adv->isAdvertising() ? 2 : 0) | (PhoneHub::pairingOpen() ? 1 << 9 : 0) |
	          (_server->getConnectedCount() << 2);
	bool scanning = NimBLEDevice::getScan()->isScanning();
	sig |= scanning ? 1 << 8 : 0;
	if (sig != lastSig) {
		lastSig = sig;
		Serial.printf("[adv] want=%d on=%d pairing=%d peers=%u hub=%d scan=%d\n", want, adv->isAdvertising(),
		              PhoneHub::pairingOpen(), (unsigned)_server->getConnectedCount(), hubLink.hubMode(), scanning);
	}
	// Bond list every 30 s (diagnostics: "keys keep getting lost").
	static uint32_t lastBondsMs = 0;
	if (millis() - lastBondsMs > 30000) {
		lastBondsMs = millis();
		int n = NimBLEDevice::getNumBonds();
		Serial.printf("[adv] own %s power %d dBm\n", NimBLEDevice::getAddress().toString().c_str(),
		              NimBLEDevice::getPower(NimBLETxPowerType::Advertise));
		Serial.printf("[adv] on=%d pairing=%d peers=%u scan=%d\n", adv->isAdvertising(), PhoneHub::pairingOpen(),
		              (unsigned)_server->getConnectedCount(), scanning);
		for (int i = 0; i < PhoneHub::kSlots; i++) {
			NimBLEAddress a;
			bool b = PhoneHub::addressOf(i, a);
			Serial.printf("[slot] Phone %d: %s%s%s\n", i + 1, b ? a.toString().c_str() : "-",
			              PhoneHub::connected(i) ? " linked" : "",
			              PhoneHub::at(i)->isActive() ? " in-rig" : "");
		}
		for (uint16_t h : _server->getPeerDevices()) {
			NimBLEConnInfo ci = _server->getPeerInfoByHandle(h);
			Serial.printf("[peer] conn %u %s id %s enc=%d bond=%d itvl=%u lat=%u to=%u0ms%s\n", h,
			              ci.getAddress().toString().c_str(), ci.getIdAddress().toString().c_str(),
			              ci.isEncrypted(), ci.isBonded(), ci.getConnInterval(),
			              ci.getConnLatency(), ci.getConnTimeout(), hubLink.isReceiver(h) ? " RX" : "");
		}
		Serial.printf("[bonds] %d:", n);
		for (int i = 0; i < n; i++) Serial.printf(" %s", NimBLEDevice::getBondedAddress(i).toString().c_str());
		Serial.println();
	}
}

void BleServer::onConnect(NimBLEServer *server, NimBLEConnInfo &connInfo) {
	// Who it is (phone or receiver) is only known later: a phone encrypts
	// the link (HID needs it), the receiver says hello on Hub Down.
	// Supervision timeout 6 s (units of 10 ms): the radio is shared with the
	// scan and the central links, a 2 s timeout dropped links too often.
	server->updateConnParams(connInfo.getConnHandle(), 12, 24, 0, 600);
	Serial.printf("[srv] connect conn %u from %s\n", connInfo.getConnHandle(),
	              connInfo.getAddress().toString().c_str());
}

// How many times we asked each connection for a 6 s supervision timeout
// after the central changed the parameters: at most kMaxAsks, no ping-pong.
static const int kMaxAsks = 3;
static uint16_t g_askH[8];
static uint8_t g_askN[8];
static uint16_t g_askLastTo[8]; // NimBLE reports one update more than once
static int g_askCount = 0;

static int askSlot(uint16_t h) {
	for (int i = 0; i < g_askCount; i++)
		if (g_askH[i] == h) return i;
	if (g_askCount == 8) return -1;
	g_askH[g_askCount] = h;
	g_askN[g_askCount] = 0;
	g_askLastTo[g_askCount] = 0;
	return g_askCount++;
}

static void forgetAsked(uint16_t h) {
	for (int i = 0; i < g_askCount; i++)
		if (g_askH[i] == h) {
			g_askCount--;
			g_askH[i] = g_askH[g_askCount];
			g_askN[i] = g_askN[g_askCount];
			g_askLastTo[i] = g_askLastTo[g_askCount];
			return;
		}
}

void BleServer::onConnParamsUpdate(NimBLEConnInfo &connInfo) {
	uint16_t h = connInfo.getConnHandle();
	uint16_t itvl = connInfo.getConnInterval(), lat = connInfo.getConnLatency(), to = connInfo.getConnTimeout();
	Serial.printf("[srv] params conn %u itvl %u lat %u timeout %u0 ms\n", h, itvl, lat, to);
	if (!connInfo.isSlave()) return;
	if (to >= 600) {
		int i = askSlot(h);
		if (i >= 0) g_askLastTo[i] = to;
		return;
	}
	int i = askSlot(h);
	if (i < 0 || g_askN[i] >= kMaxAsks || g_askLastTo[i] == to) return;
	g_askLastTo[i] = to;
	uint8_t *n = &g_askN[i];
	(*n)++;
	// macOS sets 15 ms, latency 22, 2 s timeout. Keep its interval and
	// latency, ask for 6 s (Apple's max).
	_server->updateConnParams(h, itvl, itvl, lat, 600);
	Serial.printf("[srv] ask conn %u timeout 6 s (#%u)\n", h, *n);
}

void BleServer::onDisconnect(NimBLEServer *, NimBLEConnInfo &connInfo, int reason) {
	uint16_t h = connInfo.getConnHandle();
	forgetAsked(h);
	Serial.printf("[srv] disconnect conn %u reason 0x%x\n", h, reason);
	PhoneHub::onPeerDisconnected(h);
	hubLink.onPeerDisconnected(h);
}

void BleServer::onAuthenticationComplete(NimBLEConnInfo &connInfo) {
	if (!connInfo.isSlave() || !connInfo.isEncrypted()) return; // ours as peripheral only
	PhoneHub::onEncrypted(connInfo);
}
