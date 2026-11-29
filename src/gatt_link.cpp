#include "gatt_link.h"

#include <Arduino.h>

#include "hub_link.h"

static GattLink *g_links[GattLink::kMaxLinks];
static int g_count = 0;

GattLink::GattLink(const GattSpec &spec, GattListener *listener)
	: _spec(spec), _listener(listener), _id(g_count) {
	if (g_count < kMaxLinks) g_links[g_count++] = this;
}

int GattLink::count() { return g_count; }
GattLink *GattLink::at(int id) { return id >= 0 && id < g_count ? g_links[id] : nullptr; }

void GattLink::write(int c, const void *data, size_t len) {
	if (!has(c)) return;
	if (hubLink.hubMode()) {
		hubLink.sendWrite(_id, c, static_cast<const uint8_t *>(data), len);
	} else if (_chars[c]) {
		_chars[c]->writeValue(static_cast<const uint8_t *>(data), len, false);
	}
}

void GattLink::setWanted(bool w) {
	_wanted = w;
	if (!w && _client) _client->disconnect(); // hub mode: HubLink sends "off"
}

bool GattLink::matches(const NimBLEAdvertisedDevice *adv) const {
	if (_spec.matchService && adv->haveServiceUUID() && adv->isAdvertisingService(NimBLEUUID(_spec.service)))
		return true;
	if (!_spec.name || !adv->haveName()) return false;
	const std::string n = adv->getName();
	return _spec.namePrefix ? n.compare(0, strlen(_spec.name), _spec.name) == 0 : n == _spec.name;
}

void GattLink::connect(const NimBLEAdvertisedDevice *adv) {
	_client = NimBLEDevice::createClient();
	_client->setClientCallbacks(this, false);
	if (!_client->connect(adv)) {
		NimBLEDevice::deleteClient(_client);
		_client = nullptr;
		return;
	}
	NimBLERemoteService *svc = _client->getService(NimBLEUUID(_spec.service));
	if (!svc) {
		_client->disconnect();
		return;
	}
	_mask = 0;
	for (int c = 0; c < _spec.charCount; c++) {
		_chars[c] = svc->getCharacteristic(NimBLEUUID(_spec.chars[c]));
		if (!_chars[c]) continue;
		_mask |= 1 << c;
		if (((_spec.notifyMask >> c) & 1) && _chars[c]->canNotify()) {
			_chars[c]->subscribe(true, [this, c](NimBLERemoteCharacteristic *, uint8_t *data, size_t len, bool) {
				_listener->onNotify(c, data, len);
			});
		}
	}
	_up = true;
	_listener->onLinkUp();
}

void GattLink::onDisconnect(NimBLEClient *, int reason) {
	Serial.printf("[link %u] direct disconnect 0x%x\n", _id, reason);
	// In hub mode the receiver's link state is already in _up/_mask.
	bool direct = !hubLink.hubMode();
	bool was = direct && _up;
	if (direct) {
		_up = false;
		_mask = 0;
	}
	for (auto &ch : _chars) ch = nullptr;
	if (_client) {
		NimBLEDevice::deleteClient(_client);
		_client = nullptr;
	}
	if (was) _listener->onLinkDown();
}

void GattLink::dropDirect() {
	if (_client) _client->disconnect();
}

void GattLink::hubUp(uint8_t mask, int gen) {
	if (_up && _mask == mask && gen >= 0 && gen == _gen) return; // the receiver repeats its state
	_gen = gen;
	if (_up) _listener->onLinkDown(); // receiver reconnected the device
	_mask = mask;
	_up = true;
	_listener->onLinkUp();
}

void GattLink::hubDown() {
	if (!_up) return;
	_up = false;
	_mask = 0;
	_listener->onLinkDown();
}

void GattLink::hubNotify(int c, const uint8_t *data, size_t len) {
	if (_up) _listener->onNotify(c, data, len);
}
