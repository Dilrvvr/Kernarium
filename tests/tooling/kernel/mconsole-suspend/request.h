/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The members of the management console's request that the receive of the
 * socket the host passes in uses, which test_darwin_mconsole_suspend.py cuts
 * out of the series' topic and compiles with this header in front.
 */
#ifndef MCONSOLE_REQUEST_H
#define MCONSOLE_REQUEST_H

#include <stdint.h>

typedef uint32_t u32;

struct mconsole_request {
	u32 magic;
	u32 version;
	u32 len;
	char data[512];
};

struct mc_request {
	int passed;
	u32 id;
	unsigned int originlen;
	int len;
	struct mconsole_request request;
};

#ifdef __cplusplus
extern "C" {
#endif
int test_take_socket(int fd);
int test_take_request(int fd, struct mc_request *req);
#ifdef __cplusplus
}
#endif

#endif
