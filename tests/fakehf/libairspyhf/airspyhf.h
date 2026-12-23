// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// The part of libairspyhf's interface that src/device_airspyhf.cpp uses, for the stand-in in tests/fake_airspyhf.cpp.
// The real header is not needed to run the tests, and is never mixed with this one.
#include <cstdint>

#define MAX_VERSION_STRING_SIZE 64
enum { AIRSPYHF_SUCCESS = 0, AIRSPYHF_ERROR = -1 };
struct airspyhf_device_t;
struct airspyhf_complex_float_t { float re, im; };
struct airspyhf_transfer_t { airspyhf_device_t* device; void* ctx; airspyhf_complex_float_t* samples; int sample_count; uint64_t dropped_samples; };
struct airspyhf_read_partid_serialno_t { uint32_t part_id; uint32_t serial_no[4]; };
struct airspyhf_lib_version_t { uint32_t major_version, minor_version, revision; };
using airspyhf_sample_block_cb_fn = int (*)(airspyhf_transfer_t*);

extern "C" {
void airspyhf_lib_version(airspyhf_lib_version_t*);
int airspyhf_open(airspyhf_device_t**);
int airspyhf_open_sn(airspyhf_device_t**, uint64_t serial);
int airspyhf_close(airspyhf_device_t*);
int airspyhf_version_string_read(airspyhf_device_t*, char*, uint8_t);
int airspyhf_board_partid_serialno_read(airspyhf_device_t*, airspyhf_read_partid_serialno_t*);
int airspyhf_get_samplerates(airspyhf_device_t*, uint32_t*, uint32_t);
int airspyhf_set_samplerate(airspyhf_device_t*, uint32_t);
int airspyhf_get_att_steps(airspyhf_device_t*, void*, uint32_t);
int airspyhf_start(airspyhf_device_t*, airspyhf_sample_block_cb_fn, void*);
int airspyhf_stop(airspyhf_device_t*);
int airspyhf_is_streaming(airspyhf_device_t*);
int airspyhf_set_freq_double(airspyhf_device_t*, double);
int airspyhf_set_hf_att(airspyhf_device_t*, uint8_t);
int airspyhf_set_hf_agc(airspyhf_device_t*, uint8_t);
int airspyhf_set_hf_lna(airspyhf_device_t*, uint8_t);
}
