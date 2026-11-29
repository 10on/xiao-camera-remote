#pragma once

#include <NimBLEDevice.h>

// Hub link — the remote's only link to the DVH Receiver (nice!nano in the
// Mac's USB, davinchi-helper tools/dvh-rx; protocol: docs/remote-ble.md).
//
// The receiver connects as a central (no pairing) and says hello. From then
// on the remote is in *hub mode*: it drops its own phone links and stops
// advertising; the receiver holds the phones (HID shutter) and the remote
// only tells it what to do. Without a receiver the remote works on its own,
// exactly as before (direct mode).
//
//   Up   (NOTIFY, remote -> receiver), Down (WRITE, receiver -> remote):
//   ASCII lines, one per write/notify, fields separated by spaces.
//
//   remote -> receiver                 receiver -> remote
//   H 1          hello / mode on       H 1          hello
//   P i a addr   phone slot i:         L i 0|1      slot i phone linked
//                a=1 in the rig,       N i addr     new phone paired -> slot i
//                addr hex:type or -
//   C i          shutter click slot i
//   T / S        take / stop (-> Mac)
//   X i          forget slot i's phone
//   G n f name   motion device link n: spec    U n mask     link n up, mask = chars found
//   G n s uuid   service                       D n          link n down
//   G n c i uuid notify  characteristic i       V n i hex    notification from char i
//   G n on|off   hold / release the link
//   W n i hex    write without response to char i
class HubLink : public NimBLECharacteristicCallbacks {
public:
	static constexpr const char *kServiceUuid = "d7b10001-6e0d-4c1e-8f3a-5d1a7e000000";
	static constexpr const char *kUpUuid = "d7b10002-6e0d-4c1e-8f3a-5d1a7e000000";
	static constexpr const char *kDownUuid = "d7b10003-6e0d-4c1e-8f3a-5d1a7e000000";

	// After the receiver's link drops, phones stay "away" this long before
	// the remote takes them back (a short dropout shouldn't bounce phones).
	static const uint32_t kGraceMs = 3000;

	void setup(NimBLEServer *server); // from BleServer::begin(), before start()
	void tick();                      // each loop: Down lines, mode, phone table

	// Hub mode: the receiver holds the phones. True from its hello until
	// kGraceMs after its link drops.
	bool hubMode() const { return _hub; }
	bool receiverConnected() const { return _rx != kNone; }
	bool isReceiver(uint16_t connHandle) const { return _rx != kNone && _rx == connHandle; }

	// Phones in hub mode (PhoneHub/PhoneDevice).
	bool phoneLinked(int slot) const { return _hub && slot >= 0 && slot < 4 && _linked[slot]; }
	void click(int slot);
	void sendWrite(int link, int c, const uint8_t *data, size_t len);
	void forget(int slot);

	// Take start/end for the Mac. stop() is a no-op unless a take was
	// started, so every path that ends a take can call it unconditionally.
	void take();
	void stop();

	void onPeerDisconnected(uint16_t connHandle);

	// NimBLECharacteristicCallbacks (NimBLE host task)
	void onWrite(NimBLECharacteristic *chr, NimBLEConnInfo &connInfo) override;

private:
	static constexpr uint16_t kNone = 0xFFFF;

	void send(const char *line);
	void handle(const char *line);
	void enterHub();
	void leaveHub();
	void sendPhones(bool force);
	void sendLinks();

	NimBLECharacteristic *_up = nullptr;
	NimBLECharacteristic *_down = nullptr;
	volatile uint16_t _rx = kNone; // receiver's conn handle (after hello)
	bool _hub = false;
	uint32_t _lostAtMs = 0;
	bool _lost = false;
	bool _linked[4] = {};
	char _sent[4][32] = {}; // last P line per slot
	bool _inTake = false;

	// Down lines, host task -> loop.
	static const int kQueue = 8;
	char _q[kQueue][160];
	uint16_t _qConn[kQueue];
	volatile uint8_t _qHead = 0, _qTail = 0;
};

extern HubLink hubLink;
