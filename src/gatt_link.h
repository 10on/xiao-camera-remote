#pragma once

#include <NimBLEDevice.h>

// One motion device's GATT link (slider, dolly, turntables), either direct
// (the remote's own NimBLE client) or through the DVH Receiver (hub mode,
// HubLink): the driver only sees up/down, notifications and writes by
// characteristic index, and never knows which.
struct GattSpec {
	const char *name;       // advertised name (nullptr: none)
	bool namePrefix;        // name matches as a prefix
	const char *service;    // service UUID
	bool matchService;      // the service UUID in the advertisement matches too
	uint8_t charCount;      // <= kMaxChars
	const char *chars[6];   // characteristic UUIDs, index = c
	uint8_t notifyMask;     // bit c: subscribe to c
};

class GattListener {
public:
	virtual void onLinkUp() = 0;   // characteristics known, ready for writes
	virtual void onLinkDown() = 0;
	virtual void onNotify(int c, const uint8_t *data, size_t len) = 0;
};

class GattLink : public NimBLEClientCallbacks {
public:
	static const int kMaxChars = 6;
	static const int kMaxLinks = 6;

	GattLink(const GattSpec &spec, GattListener *listener);

	uint8_t id() const { return _id; }
	const GattSpec &spec() const { return _spec; }

	bool up() const { return _up; }
	bool has(int c) const { return _up && ((_mask >> c) & 1); }
	void write(int c, const void *data, size_t len); // without response

	bool wanted() const { return _wanted; }
	void setWanted(bool w); // false: disconnect

	// Direct mode (BleManager).
	bool matches(const NimBLEAdvertisedDevice *adv) const;
	void connect(const NimBLEAdvertisedDevice *adv);

	// Hub mode (HubLink).
	static int count();
	static GattLink *at(int id);
	void dropDirect();                 // entering hub mode
	void hubUp(uint8_t mask, int gen = -1); // gen: the receiver's connection count, -1 unknown
	void hubDown();
	void hubNotify(int c, const uint8_t *data, size_t len);
	bool hubRequested = false;         // HubLink: spec + "on" sent

	// NimBLEClientCallbacks
	void onDisconnect(NimBLEClient *client, int reason) override;

private:
	const GattSpec _spec; // a copy: turntables build theirs per profile
	GattListener *_listener;
	uint8_t _id;
	bool _wanted = false;
	volatile bool _up = false;
	uint8_t _mask = 0;
	int _gen = -1;
	NimBLEClient *_client = nullptr;
	NimBLERemoteCharacteristic *_chars[kMaxChars] = {};
};
