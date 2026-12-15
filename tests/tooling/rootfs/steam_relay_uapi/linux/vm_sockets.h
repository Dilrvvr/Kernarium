// SPDX-License-Identifier: GPL-2.0-or-later
// Test stand-in for the fields the relay compiles against. No kernel ABI claim.
#pragma once
#include <sys/socket.h>
#ifndef AF_VSOCK
#define AF_VSOCK 40
#endif
#define VMADDR_CID_ANY (-1U)
#define VMADDR_CID_HOST 2U
struct sockaddr_vm { unsigned short svm_family; unsigned int svm_port, svm_cid; };
#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 0x80000
#endif
#ifndef SOCK_NONBLOCK
#define SOCK_NONBLOCK 0x800
#endif
extern "C" int accept4(int, struct sockaddr*, socklen_t*, int);
