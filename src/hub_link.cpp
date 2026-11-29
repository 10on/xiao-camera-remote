#include "hub_link.h"

#include <stdio.h>
#include <string.h>

#include "devices/phone_device.h"
#include "gatt_link.h"

HubLink hubLink;

static NimBLEServer *g_server = nullptr;

void HubLink::setup(NimBLEServer *server) {
	g_server = server;
	NimBLEService *svc = server->createService(kServiceUuid);
	_up = svc->createCharacteristic(kUpUuid, NIMBLE_PROPERTY::NOTIFY);
	_down = svc->createCharacteristic(kDownUuid, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR);
	_down->setCallbacks(this);
}

void HubLink::send(const char *line) {
	uint16_t h = _rx;
	if (!_up || h == kNone) return;
	bool ok = _up->notify(reinterpret_cast<const uint8_t *>(line), strlen(line), h);
	Serial.printf("[hub] > %s%s\n", line, ok ? "" : " FAILED");
}

// Host task: queue the line, handle() runs from tick().
void HubLink::onWrite(NimBLECharacteristic *chr, NimBLEConnInfo &connInfo) {
	if (chr != _down) return;
	uint8_t next = (_qHead + 1) % kQueue;
	if (next == _qTail) return; // full: drop
	NimBLEAttValue v = chr->getValue();
	size_t n = v.length() < sizeof(_q[0]) - 1 ? v.length() : sizeof(_q[0]) - 1;
	memcpy(_q[_qHead], v.data(), n);
	_q[_qHead][n] = 0;
	_qConn[_qHead] = connInfo.getConnHandle();
	_qHead = next;
}

void HubLink::tick() {
	while (_qTail != _qHead) {
		uint16_t h = _qConn[_qTail];
		char line[sizeof(_q[0])];
		memcpy(line, _q[_qTail], sizeof(line));
		_qTail = (_qTail + 1) % kQueue;
		Serial.printf("[hub] < %s (conn %u)\n", line, h);
		if (line[0] == 'H') {
			// A repeated hello from the same receiver (its ack got lost) only
			// gets the answer again: re-entering would drop every device.
			bool again = _hub && !_lost && h == _rx;
			_rx = h;
			_lost = false;
			send("H 2"); // 2: state lines may repeat, apply them idempotently
			if (!again) enterHub();
		} else if (h == _rx) {
			handle(line);
		}
	}
	if (_hub && _lost && millis() - _lostAtMs >= kGraceMs) leaveHub();
	if (_hub && _rx != kNone) {
		sendPhones(false);
		sendLinks();
	}
}

void HubLink::handle(const char *line) {
	int slot = -1, v = 0;
	char addr[24];
	if (sscanf(line, "L %d %d", &slot, &v) == 2 && slot >= 0 && slot < 4) {
		_linked[slot] = v != 0;
	} else if (sscanf(line, "N %d %23s", &slot, addr) == 2 && slot >= 0 && slot < 4) {
		PhoneHub::bindFromHub(slot, addr);
		_sent[slot][0] = 0; // echo the new binding back
	} else if (sscanf(line, "U %d %d", &slot, &v) == 2) {
		int gen = -1;
		sscanf(line, "U %*d %*d %d", &gen);
		if (GattLink *l = GattLink::at(slot)) l->hubUp((uint8_t)v, gen);
	} else if (sscanf(line, "D %d", &slot) == 1) {
		if (GattLink *l = GattLink::at(slot)) l->hubDown();
	} else if (line[0] == 'V') {
		int c = -1, pos = 0;
		if (sscanf(line, "V %d %d %n", &slot, &c, &pos) < 2 || !pos) return;
		uint8_t buf[72];
		size_t n = 0;
		for (const char *p = line + pos; p[0] && p[1] && n < sizeof(buf); p += 2) {
			unsigned b;
			if (sscanf(p, "%2x", &b) != 1) break;
			buf[n++] = (uint8_t)b;
		}
		if (GattLink *l = GattLink::at(slot)) l->hubNotify(c, buf, n);
	}
}

void HubLink::enterHub() {
	if (!_hub) Serial.println("[hub] mode on: receiver holds the phones");
	_hub = true;
	memset(_linked, 0, sizeof(_linked));
	for (auto &s : _sent) s[0] = 0;
	for (int i = 0; i < GattLink::count(); i++) {
		GattLink::at(i)->hubDown(); // a receiver that came back: start over
		GattLink::at(i)->hubRequested = false;
		GattLink::at(i)->dropDirect();
	}
	// The receiver takes over: drop every other peer (phones).
	if (g_server)
		for (uint16_t h : g_server->getPeerDevices())
			if (h != _rx) g_server->disconnect(h);
	sendPhones(true);
}

void HubLink::leaveHub() {
	Serial.println("[hub] mode off: remote holds the phones");
	_hub = false;
	_lost = false;
	memset(_linked, 0, sizeof(_linked));
	for (int i = 0; i < GattLink::count(); i++) { // BleManager reconnects them directly
		GattLink::at(i)->hubDown();
		GattLink::at(i)->hubRequested = false;
	}
}

// Ask the receiver to hold the links the rig wants, release the rest.
void HubLink::sendLinks() {
	for (int i = 0; i < GattLink::count(); i++) {
		GattLink *l = GattLink::at(i);
		if (l->wanted() == l->hubRequested) continue;
		char line[80];
		if (l->wanted()) {
			const GattSpec &sp = l->spec();
			snprintf(line, sizeof(line), "G %d %d %s", i, (sp.namePrefix ? 1 : 0) | (sp.matchService ? 2 : 0),
			         sp.name ? sp.name : "-");
			send(line);
			snprintf(line, sizeof(line), "G %d s %s", i, sp.service);
			send(line);
			for (int c = 0; c < sp.charCount; c++) {
				snprintf(line, sizeof(line), "G %d c %d %s %d", i, c, sp.chars[c], (sp.notifyMask >> c) & 1);
				send(line);
			}
			snprintf(line, sizeof(line), "G %d on", i);
		} else {
			snprintf(line, sizeof(line), "G %d off", i);
			l->hubDown();
		}
		send(line);
		l->hubRequested = l->wanted();
	}
}

void HubLink::sendWrite(int link, int c, const uint8_t *data, size_t len) {
	char line[160];
	int n = snprintf(line, sizeof(line), "W %d %d ", link, c);
	for (size_t i = 0; i < len && n < (int)sizeof(line) - 3; i++) n += snprintf(line + n, 3, "%02x", data[i]);
	send(line);
}

void HubLink::sendPhones(bool force) {
	for (int i = 0; i < PhoneHub::kSlots && i < 4; i++) {
		char line[32];
		PhoneHub::hubLine(i, line, sizeof(line));
		if (!force && strcmp(line, _sent[i]) == 0) continue;
		strncpy(_sent[i], line, sizeof(_sent[i]) - 1);
		send(line);
	}
}

void HubLink::click(int slot) {
	char line[8];
	snprintf(line, sizeof(line), "C %d", slot);
	send(line);
}

void HubLink::forget(int slot) {
	char line[8];
	snprintf(line, sizeof(line), "X %d", slot);
	send(line);
}

void HubLink::take() {
	_inTake = true;
	send("T");
}

void HubLink::stop() {
	if (!_inTake) return;
	_inTake = false;
	send("S");
}

void HubLink::onPeerDisconnected(uint16_t connHandle) {
	if (_rx != connHandle) return;
	Serial.printf("[hub] receiver lost (conn %u)\n", connHandle);
	_rx = kNone;
	_lost = true;
	_lostAtMs = millis();
}
