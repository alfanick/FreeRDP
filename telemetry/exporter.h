/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <net/if.h>
#include <netinet/in.h>
#include <json-c/json.h>

#define SAMPLE_MAX 16384
#define STALE_MS 10000
#define DEFAULT_PORT 9339

struct endpoint
{
	char device[IF_NAMESIZE];
	char ip[INET6_ADDRSTRLEN + IF_NAMESIZE + 1];
	uint16_t port;
	unsigned index;
};

struct exporter
{
	uint64_t started, last, requests, errors;
	double duration;
	bool stopped;
	json_object* sample;
};

int resolve_endpoint(struct endpoint* ep);
int listen_http(const struct endpoint* ep, char* url, size_t size);
bool accept_sample(struct exporter* e, const char* data, size_t size, uint64_t now);
void expose(FILE* f, const struct exporter* e, uint64_t now);
