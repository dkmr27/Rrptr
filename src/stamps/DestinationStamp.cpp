#include "stamps/DestinationStamp.h"

#if defined(RRPTR_DSTAMP_TEST)

#include <Arduino.h>
#include <stdio.h>
#include <string.h>

#include <microReticulum/Identity.h>
#include <microReticulum/Reticulum.h>
#include <microReticulum/Transport.h>
#include <microReticulum/Cryptography/Random.h>
#include <microReticulum/Utilities/OS.h>

#include "log/Log.h"

#if defined(DSTAMP_CC310)
#include "board/nrf52/Cc310.h"
#endif

using RNS::Bytes;

namespace stamps {

static const size_t HASH_LEN = 32;
static const uint32_t SLICE_MS = 10;
static const uint32_t REPORT_MS = 5UL * 60 * 1000;
static const uint8_t EXT_MARKER = 0xc1;
// The link request cost of 12.5, fraction byte first, as RNS announces by default
static const uint8_t LINK_COST[2] = {0x80, 0x0c};

static const size_t MAX_STAMPS = 4;
static DestinationStamp* registered[MAX_STAMPS];
static size_t registered_count = 0;

// SHA-256 result as a number at most 2^(256 - value): `value` leading zero
// bits, or exactly that power of two
static bool meets_value(const uint8_t* digest, int value) {
	int zeros = 0;
	size_t i = 0;
	while (i < HASH_LEN && digest[i] == 0) { zeros += 8; i++; }
	if (i < HASH_LEN) {
		uint8_t b = digest[i];
		while (!(b & 0x80)) { zeros++; b <<= 1; }
	}
	if (zeros >= value) return true;
	if (zeros != value - 1) return false;
	// The power of two: the one bit set and nothing after it
	uint8_t first = digest[i];
	if (first & (first - 1)) return false;
	for (size_t j = i + 1; j < HASH_LEN; j++) if (digest[j]) return false;
	return true;
}

bool DestinationStamp::valid(const uint8_t* candidate) const {
	SHA256 attempt(_digest);
	attempt.update(candidate, LEN);
	uint8_t digest[HASH_LEN];
	attempt.finalize(digest, sizeof(digest));
	return meets_value(digest, VALUE);
}

// The saved stamp, if it is for this destination and still valid
bool DestinationStamp::load() {
	if (!RNS::Utilities::OS::file_exists(_path)) return false;
	Bytes saved;
	if (RNS::Utilities::OS::read_file(_path, saved) != 16 + LEN) return false;
	if (memcmp(saved.data(), _material, 16)) return false;
	if (!valid(saved.data() + 16)) return false;
	memcpy(_stamp, saved.data() + 16, LEN);
	return true;
}

void DestinationStamp::save() {
	Bytes saved(_material, 16);
	saved << Bytes(_stamp, LEN);
	if (RNS::Utilities::OS::write_file(_path, saved) != saved.size()) {
		R_WARNING("%s: could not save the destination stamp", _label);
	}
}

void DestinationStamp::begin(const RNS::Destination& dest, const char* full_name, const char* file) {
	snprintf(_label, sizeof(_label), "%s", file);
	snprintf(_path, sizeof(_path), "%s/%s", RNS::Reticulum::storagepath(), file);
	if (registered_count < MAX_STAMPS) registered[registered_count++] = this;

	Bytes material = dest.hash();
	material << RNS::Transport::identity().get_public_key();
	material << RNS::Identity::full_hash(Bytes((const uint8_t*)full_name, strlen(full_name))).left(10);
	if (material.size() != MATERIAL_LEN) {
		R_WARNING("%s: destination stamp material is %u bytes", _label, (unsigned)material.size());
		_ready = true;     // announce without it rather than not at all
		return;
	}
	memcpy(_material, material.data(), MATERIAL_LEN);
	_digest.reset();
	_digest.update(_material, MATERIAL_LEN);

	if (load()) {
		_ready = true;
		_stamped = true;
		R_INFO("%s: destination stamp loaded", _label);
		return;
	}

	const char* backend = "software";
#if defined(DSTAMP_CC310)
	_use_hw = cc310::begin();
	if (_use_hw) {
		cc310::on();
		_use_hw = CRYS_HASH_Init(&_hw, CRYS_HASH_SHA256_mode) == CRYS_OK
			&& CRYS_HASH_Update(&_hw, _material, 64) == CRYS_OK;
		cc310::off();
		memcpy(_tail, _material + 64, MATERIAL_LEN - 64);
	}
	if (_use_hw) backend = "CC310";
#endif
	memcpy(_stamp, RNS::Cryptography::random(LEN).data(), LEN);
	_attempts = 0;
	_started = millis();
	_last_report = _started;
	_searching = true;
	R_INFO("%s: finding a destination stamp of value %d in %s (about %lu attempts)",
		_label, VALUE, backend, 1UL << VALUE);
}

void DestinationStamp::append(Bytes& app_data) const {
	if (!_stamped) return;
	uint8_t header[2] = {EXT_MARKER, 0x00};
	app_data << Bytes(header, 2) << Bytes(_stamp, LEN) << Bytes(LINK_COST, 2);
}

void DestinationStamp::found() {
	_searching = false;
	_ready = true;
	_stamped = true;
	save();
	uint32_t ms = millis() - _started;
	R_INFO("%s: destination stamp found in %lu s, %lu attempts, %lu per second", _label,
		(unsigned long)(ms / 1000), (unsigned long)_attempts,
		(unsigned long)(ms ? (uint64_t)_attempts * 1000 / ms : 0));
	R_INFO("%s: stamp %s", _label, Bytes(_stamp, LEN).toHex().c_str());
	R_INFO("%s: destination %s", _label, Bytes(_material, 16).toHex().c_str());
}

void DestinationStamp::step() {
	uint32_t start = millis();
	uint8_t digest[HASH_LEN];
#if defined(DSTAMP_CC310)
	if (_use_hw) cc310::on();
#endif
	do {
		for (int i = 0; i < 16; i++) {
			_attempts++;
#if defined(DSTAMP_CC310)
			if (_use_hw) {
				CRYS_HASHUserContext_t attempt;
				memcpy(&attempt, &_hw, sizeof(attempt));
				memcpy(_tail + MATERIAL_LEN - 64, _stamp, LEN);
				CRYS_HASH_Result_t result;
				CRYS_HASH_Update(&attempt, _tail, sizeof(_tail));
				CRYS_HASH_Finish(&attempt, result);
				memcpy(digest, result, HASH_LEN);
			} else
#endif
			{
				SHA256 attempt(_digest);
				attempt.update(_stamp, LEN);
				attempt.finalize(digest, sizeof(digest));
			}
			// A hardware result is checked in software before it is used
			if (meets_value(digest, VALUE) && valid(_stamp)) {
#if defined(DSTAMP_CC310)
				if (_use_hw) cc310::off();
#endif
				found();
				return;
			}
			uint32_t counter;
			memcpy(&counter, _stamp, sizeof(counter));
			counter++;
			memcpy(_stamp, &counter, sizeof(counter));
		}
	} while (millis() - start < SLICE_MS);
#if defined(DSTAMP_CC310)
	if (_use_hw) cc310::off();
#endif
	if (millis() - _last_report >= REPORT_MS) {
		_last_report = millis();
		R_INFO("%s: destination stamp search, %lu attempts in %lu s", _label, (unsigned long)_attempts,
			(unsigned long)((millis() - _started) / 1000));
	}
}

// One stamp at a time, so the first is ready as soon as it can be
void loop() {
	for (size_t i = 0; i < registered_count; i++) {
		if (registered[i]->_searching) {
			registered[i]->step();
			return;
		}
	}
}

bool busy() {
	for (size_t i = 0; i < registered_count; i++) {
		if (registered[i]->_searching) return true;
	}
	return false;
}

}

#endif
