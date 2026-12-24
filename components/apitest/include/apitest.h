/*
 * Connection test for the Filametrics API: a measurement tool, not a feature.
 *
 * It answers the two questions that decide whether the bridge can talk to
 * api.myfilametrics.com itself: how much RAM a TLS connection costs on top of
 * WiFi + BLE + MQTT, and how long DNS, the TLS handshake and a first answer
 * take from this network. Nothing is stored and nothing is booked: one GET on
 * /api/usage/, which is read-only. An API key is optional; without one the
 * server answers 401, which still measures everything except the key.
 *
 * The key arrives in the request, lives in RAM for the duration of the test
 * and is wiped afterwards. It is never logged and never put in the result.
 */
#pragma once

#include <stdbool.h>

/* host: empty = api.myfilametrics.com; another host serves as a control
 * (is it this server, or TLS on the bridge in general?). Starts a test of 1..3 runs on its own task. false = one is already running
 * or the task could not be created. */
bool apitest_start(const char *key, const char *host, int runs);

/* 0 = nothing run yet, 1 = running, 2 = finished. When finished, *json is a
 * malloc'd copy of the result that the caller frees (else NULL). */
int apitest_result(char **json);
