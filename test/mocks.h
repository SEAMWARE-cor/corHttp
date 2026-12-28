#ifndef CORHTTP_TEST_MOCKS_H_
#define CORHTTP_TEST_MOCKS_H_

//
// FILE            mocks.h
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// The functions that a test can replace - see COR_MOCK in corBase/corUnitTest.h. One line each: the makefile reads them.
//
#include <stddef.h>                     // size_t
#include <stdint.h>                     // uint32_t
#include <sys/socket.h>                 // sockaddr, socklen_t
#include <sys/types.h>                  // ssize_t, off_t
#include <time.h>                       // time_t, clockid_t, timespec

#include "corBase/corUnitTest.h"        // COR_MOCK
#include "corBase/corLinux.h"           // epoll_event

COR_MOCK(void*, malloc, (size_t size), (size))
COR_MOCK(void*, calloc, (size_t n, size_t size), (n, size))
COR_MOCK(void*, realloc, (void* p, size_t size), (p, size))
COR_MOCK(time_t, time, (time_t* timeP), (timeP))
COR_MOCK(int, clock_gettime, (clockid_t clock, struct timespec* tsP), (clock, tsP))
COR_MOCK(ssize_t, read, (int fd, void* buf, size_t size), (fd, buf, size))
COR_MOCK(ssize_t, send, (int fd, const void* buf, size_t size, int flags), (fd, buf, size, flags))
COR_MOCK(ssize_t, sendfile, (int outFd, int inFd, off_t* offsetP, size_t size), (outFd, inFd, offsetP, size))
COR_MOCK(int, socket, (int domain, int type, int protocol), (domain, type, protocol))
COR_MOCK(int, fcntl, (int fd, int cmd, int arg), (fd, cmd, arg))
COR_MOCK(int, setsockopt, (int fd, int level, int option, const void* valueP, socklen_t valueLen), (fd, level, option, valueP, valueLen))
COR_MOCK(int, listen, (int fd, int backlog), (fd, backlog))
COR_MOCK(int, accept4, (int fd, struct sockaddr* addrP, socklen_t* addrLenP, int flags), (fd, addrP, addrLenP, flags))
COR_MOCK(int, eventfd, (unsigned int count, int flags), (count, flags))
COR_MOCK(int, epoll_create1, (int flags), (flags))
COR_MOCK(int, epoll_ctl, (int epollFd, int op, int fd, struct epoll_event* eventP), (epollFd, op, fd, eventP))
COR_MOCK(int, epoll_wait, (int epollFd, struct epoll_event* eventV, int max, int timeout), (epollFd, eventV, max, timeout))

#endif  // CORHTTP_TEST_MOCKS_H_
