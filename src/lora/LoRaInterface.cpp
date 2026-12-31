#include "lora/LoRaInterface.h"

#include <microReticulum/Cryptography/Random.h>
#if defined(RRPTR_DEBUG_LOG)
#include <microReticulum/Link.h>
#include <microReticulum/Transport.h>
#endif
#include "log/Log.h"

#include "board/Board.h"
#include "neighbours/Symmetry.h"
#include "settings/Settings.h"

static const uint8_t HEADER_SPLIT = 0x01;
static const uint8_t HEADER_SEQ   = 0xF0;
// After seeing the channel busy, wait a random 0..7 slots of this many symbols,
// so nodes waiting on the same transmission do not all start together
static const uint32_t BACKOFF_SLOT_SYMBOLS = 12;
// Far longer than a scan takes at any setting; the radio is deaf during one,
// so a scan that never reports back must not leave it that way
static const uint32_t SCAN_TIMEOUT_MS = 1000;

// The context byte of a Reticulum packet: after flags, hops and 1 or 2
// addresses (bit 6 of flags)
static uint8_t packet_context(const uint8_t* data, size_t len) {
	size_t at = (data[0] & 0x40) ? 34 : 18;
	return len > at ? data[at] : 0;
}

LoRaInterface::LoRaInterface(Radio& radio, const char* name)
	: RNS::InterfaceImpl(name), _radio(radio) {
	_HW_MTU = HW_MTU;
	_IN = true;
	_OUT = true;
}

bool LoRaInterface::start() {
	update_bitrate();
	return true;
}

void LoRaInterface::set_online(bool online) {
	if (!online) {
		// Nothing queued or half-received survives a radio change
		_tx_queue.clear();
		_tx_active = false;
		_rx_seq = -1;
		board.tx_led(false);
	}
	update_bitrate();
	_online = online;
}

// LoRa bitrate from the modem settings, so microReticulum's announce rate
// limits and timeouts match the channel
void LoRaInterface::update_bitrate() {
	const RadioConfig& c = _radio.config();
	float symbol_rate = (float)c.bandwidth_hz / (float)(1UL << c.sf);
	_bitrate = (uint32_t)(c.sf * symbol_rate * 4.0f / c.cr);
}

// ─── Receive ────────────────────────────────────────────────
void LoRaInterface::loop() {
	switch (_radio.poll()) {
	case Radio::EVENT_RX_DONE: receive_frame(); break;
	case Radio::EVENT_TX_DONE: transmit_done(); break;
	case Radio::EVENT_SCAN_DONE: scan_done(); break;
	default: break;
	}
	if (_online && !_tx_active) start_next_packet();
}

void LoRaInterface::receive_frame() {
	uint8_t frame[1 + FRAME_PAYLOAD + 1];
	int16_t len = _radio.read_packet(frame, sizeof(frame));
	if (len < 0) {
		if (len == RADIO_ERR_NO_CRC) {
			_stats.rx_no_crc++;
#if defined(RRPTR_TEST_NOCRC)
			R_DEBUG("LoRa: dropped frame without CRC, RSSI %.1f, SNR %.2f", _radio.packet_rssi(), _radio.packet_snr());
#endif
		} else {
			_stats.rx_errors++;
			R_INFO("LoRa: rx error %d, RSSI %.1f, SNR %.2f", len, _radio.packet_rssi(), _radio.packet_snr());
		}
		return;
	}
	_stats.rx_frames++;
	if (len < 2) return;  // header only

	uint8_t header = frame[0];
	int16_t seq = header & HEADER_SEQ;
	const uint8_t* payload = frame + 1;
	size_t payload_len = len - 1;
	float rssi = _radio.packet_rssi();
	float snr = _radio.packet_snr();

	if (!(header & HEADER_SPLIT)) {
		// Whole packet in one frame; a waiting first half can no longer complete
		if (_rx_seq >= 0) _stats.rx_orphans++;
		_rx_seq = -1;
		deliver(payload, payload_len, rssi, snr);
		return;
	}

	if (_rx_seq == seq && _rx_len + payload_len <= HW_MTU) {
		// Second half: join the two and report the average signal
		memcpy(_rx_buf + _rx_len, payload, payload_len);
		size_t total = _rx_len + payload_len;
		_rx_seq = -1;
		deliver(_rx_buf, total, (_rx_rssi + rssi) / 2, (_rx_snr + snr) / 2);
		return;
	}

	// First half (or a new split packet replacing an unfinished one)
	if (_rx_seq >= 0) _stats.rx_orphans++;
	memcpy(_rx_buf, payload, payload_len);
	_rx_len = payload_len;
	_rx_seq = seq;
	_rx_rssi = rssi;
	_rx_snr = snr;
}

#if defined(RRPTR_DEBUG_LOG)
// microReticulum silently ignores data for a link it does not have, e.g. one a
// client still holds from before this node rebooted, or one only passing through
static void log_unknown_link(const uint8_t* data, size_t len) {
	if ((data[0] & 0x0f) != 0x0c) return;  // not DATA to a LINK destination
	size_t at = (data[0] & 0x40) ? 18 : 2;
	if (len < at + 16) return;
	RNS::Bytes id(data + at, 16);
	for (const RNS::Link& link : RNS::Transport::active_links()) {
		if (link.link_id() == id) return;
	}
	R_DEBUG("LoRa: data for link %s, which is not active on this node", id.toHex().c_str());
}
#endif

void LoRaInterface::deliver(const uint8_t* data, size_t len, float rssi, float snr) {
	_stats.rx_packets++;
	// INFO, so a release build with `log on` shows the node is working
	R_INFO("LoRa: rx %u bytes, flags 0x%02x, context 0x%02x, RSSI %.1f, SNR %.2f", (unsigned)len,
		data[0], packet_context(data, len), rssi, snr);
#if defined(RRPTR_DEBUG_LOG)
	log_unknown_link(data, len);
#endif
	symmetry::received(data, len, rssi, snr);
	if (symmetry::filtered(data, len)) return;
	std::shared_ptr<RNS::InterfaceImpl> self = shared_from_this();
	RNS::Interface iface(self);
	iface.r_stat_rssi(rssi);
	iface.r_stat_snr(snr);
	iface.handle_incoming(RNS::Bytes(data, len));
}

// ─── Transmit ───────────────────────────────────────────────
bool LoRaInterface::send_outgoing(const RNS::Bytes& data) {
	if (!_online) return false;
	if (data.size() == 0 || data.size() > HW_MTU || _tx_queue.size() >= TX_QUEUE_MAX) {
		_stats.tx_dropped++;
		R_WARNING("LoRa: dropped outgoing packet (%u bytes, %u queued)", data.size(), _tx_queue.size());
		return false;
	}
	_tx_queue.push_back(data);
	return true;
}

void LoRaInterface::start_next_packet() {
	if (_radio.scanning()) {
		if (millis() - _scan_started >= SCAN_TIMEOUT_MS) {
			R_WARNING("LoRa: channel scan timed out");
			_radio.start_receive();
		}
		return;
	}
	if (_tx_queue.empty() || _radio.transmitting()) return;
	// Listen before talk: let a frame being received finish first. Both channel
	// access modes need this, as a scan would cut that frame off.
	if (_radio.receiving_packet()) {
		_channel_busy = true;
		return;
	}
	if (_channel_busy) {
		start_backoff();
		return;
	}
	if ((int32_t)(millis() - _backoff_until) < 0) return;

	if (settings::channel_access == settings::CHANNEL_CAD) {
		_scan_started = millis();
		if (_radio.start_scan() == RADIOLIB_ERR_NONE) return;
	}
	send_next_packet();
}

// The channel was busy and has cleared: pick the random wait
void LoRaInterface::start_backoff() {
	_channel_busy = false;
	_stats.tx_busy++;
	const RadioConfig& c = _radio.config();
	uint32_t symbol_us = (1000000UL << c.sf) / c.bandwidth_hz;
	uint32_t slots = RNS::Cryptography::random(1).data()[0] & 0x07;
	_backoff_until = millis() + slots * BACKOFF_SLOT_SYMBOLS * symbol_us / 1000;
}

void LoRaInterface::scan_done() {
	if (!_online) return;  // switched off during the scan: leave the radio as it is
	bool busy = _radio.scan_found_activity();
	if (busy || _tx_queue.empty()) {
		// Straight back to receive, in time to catch what the scan heard
		_radio.start_receive();
		if (busy) _channel_busy = true;
		return;
	}
	send_next_packet();
}

void LoRaInterface::send_next_packet() {
	_tx_packet = _tx_queue.front();
	_tx_queue.pop_front();
	_tx_sent = 0;
	_tx_header = RNS::Cryptography::random(1).data()[0] & HEADER_SEQ;
	if (_tx_packet.size() > FRAME_PAYLOAD) _tx_header |= HEADER_SPLIT;
	_tx_active = true;
	board.tx_led(true);

	size_t len = std::min(_tx_packet.size(), FRAME_PAYLOAD);
	transmit_frame(_tx_packet.data(), len);
}

void LoRaInterface::transmit_frame(const uint8_t* data, size_t len) {
	_tx_frame[0] = _tx_header;
	memcpy(_tx_frame + 1, data, len);
	_tx_sent += len;
	_stats.tx_airtime_ms += _radio.time_on_air_us(1 + len) / 1000;
	int16_t state = _radio.start_transmit(_tx_frame, 1 + len);
	if (state != RADIOLIB_ERR_NONE) {
		R_ERROR("LoRa: transmit failed (%d)", state);
		_stats.tx_dropped++;
		_tx_active = false;
		board.tx_led(false);
	}
}

void LoRaInterface::transmit_done() {
	if (!_tx_active) return;
	if (_tx_sent < _tx_packet.size()) {
		// Second half of a split packet, straight after the first
		transmit_frame(_tx_packet.data() + _tx_sent, _tx_packet.size() - _tx_sent);
		return;
	}
	_tx_active = false;
	board.tx_led(false);
	_stats.tx_packets++;
	R_INFO("LoRa: tx %u bytes, flags 0x%02x, context 0x%02x", (unsigned)_tx_packet.size(),
		_tx_packet.data()[0], packet_context(_tx_packet.data(), _tx_packet.size()));
	symmetry::sent(_tx_packet.data(), _tx_packet.size());
	handle_outgoing(_tx_packet);
}
