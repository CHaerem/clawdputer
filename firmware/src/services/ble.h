#pragma once

#include <string>

#include "core/event_bus.h"

namespace ble {

// Initialise NimBLE, register both the Nordic UART Service (buddy) and the
// clawd-bridge service, and start advertising. Connection events are
// published on the global event bus tagged with the source link.
void begin();

// Send one line on the given link (a trailing '\n' is appended). No-op if no
// peer is subscribed to that link's TX characteristic.
void sendLine(EventSource source, const std::string& line);

// True iff a peer has notifications enabled on the given link's TX.
bool isConnected(EventSource source);

std::string deviceName();
void        setDeviceName(const std::string& name);

// Erase stored bonds. The next pairing will display a fresh passkey.
void clearBonds();

// Power-management hooks. Framework calls pause() when the active app
// declares SVC_NONE; resume() when an app with SVC_BLE is entered.
// pause() stops advertising only — existing connections survive.
void pause();
void resume();
bool isPaused();

// Thread-safe broadcast control. Unlike pause() these do NOT tear down
// NimBLE; they just toggle the advertising broadcast via NimBLE's
// internal host-task command queue, so calling them from a background
// task is safe. Used by services that need to silence the radio for
// the duration of an HTTPS handshake (WiFi/BT coexistence) without
// dropping any active GATT connections.
void stopAdvertising();
void startAdvertising();

// Heavy variant: fully tear down NimBLE to release ~80 KB of heap for
// memory-hungry apps (SSH/TLS handshakes). reinit() rebuilds via begin().
// Any existing peer connections are dropped; the peer must reconnect.
void deinit();
void reinit();

}  // namespace ble
