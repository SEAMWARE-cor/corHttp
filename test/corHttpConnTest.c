//
// FILE            corHttpConnTest.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
#include <errno.h>                      // errno, EBADF
#include <fcntl.h>                      // fcntl, F_GETFD
#include <limits.h>                     // INT_MAX
#include <string.h>                     // memset
#include <unistd.h>                     // pipe, close

#include "corBase/corUnitTest.h"        // COR_TEST, COR_CHECK*
#include "corAlloc/corAlloc.h"          // corAlloc
#include "corHttp/CorHttp.h"
#include "corHttp/corHttpInternal.h"    // corHttpConn*

#include "mocks.h"                      // mallocMock, callocMock, reallocMock


static CorHttpServer server;

static bool isOpen(int fd)
{
  return fcntl(fd, F_GETFD, 0) != -1;
}


COR_TEST(monotonicClock)
{
  uint64_t t1 = corHttpNowMs();
  usleep(20000);
  uint64_t t2 = corHttpNowMs();

  COR_CHECK((t2 - t1 >= 19) && (t2 - t1 < 10000));
}


COR_TEST(getAndPut)
{
  int fds[2];

  COR_CHECK_INT(pipe(fds), 0);
  COR_CHECK_INT(corHttpConnPoolInit(&server, 2), CorHttpOk);

  CorHttpConn* aP = corHttpConnGet(&server, fds[0]);
  CorHttpConn* bP = corHttpConnGet(&server, -1);

  COR_CHECK((aP != NULL) && (bP != NULL) && (aP != bP));
  COR_CHECK(corHttpConnGet(&server, -1) == NULL);                     // the pool is exhausted
  COR_CHECK_INT(server.activeConns, 2);
  COR_CHECK_INT(aP->fd, fds[0]);
  COR_CHECK_INT(aP->fileFd, -1);
  COR_CHECK_INT(aP->contentLength, -1);
  COR_CHECK_INT(aP->state, COR_HTTP_CONN_READING);
  COR_CHECK_INT(aP->bufSize, COR_HTTP_INITIAL_BUF_SIZE);
  COR_CHECK(aP->keepAlive && (aP->serverP == &server));

  corHttpConnPut(&server, aP);
  COR_CHECK_INT(isOpen(fds[0]), false);                               // closed with it
  COR_CHECK_INT(server.activeConns, 1);
  corHttpConnPut(&server, aP);                                        // once more changes nothing
  COR_CHECK_INT(server.activeConns, 1);

  COR_CHECK(corHttpConnGet(&server, -1) == aP);                       // used again
  COR_CHECK(corHttpConnGet(&server, -1) == NULL);

  corHttpConnPut(&server, aP);
  corHttpConnPut(&server, bP);
  corHttpConnPoolRelease(&server);
  corHttpConnPoolRelease(&server);
  COR_CHECK(server.connPool == NULL);
  close(fds[1]);
}


//
// The pool released with requests still on their connections: the sockets, the buffers, the requests' memory, the files
//
COR_TEST(releaseWithRequests)
{
  int fds[2];
  int files[2];

  COR_CHECK_INT(pipe(fds), 0);
  COR_CHECK_INT(pipe(files), 0);
  corHttpConnPoolInit(&server, 4);

  CorHttpConn* connP = corHttpConnGet(&server, fds[0]);

  corHttpConnGet(&server, fds[1]);
  corHttpConnPut(&server, corHttpConnGet(&server, -1));
  COR_CHECK(corAlloc(&connP->alloc, 100000) != NULL);                 // more than the connection's own
  COR_CHECK(corAlloc(&connP->alloc, 6000) != NULL);
  COR_CHECK(corAlloc(&connP->alloc, 6000) != NULL);
  corHttpResponseFile(connP, files[0], 0, 10);
  corHttpResponseStatus(connP, 200);
  COR_CHECK_INT(corHttpResponseRender(connP), CorHttpOk);

  corHttpConnPoolRelease(&server);
  COR_CHECK_INT(isOpen(fds[0]) || isOpen(fds[1]) || isOpen(files[0]), false);
  close(files[1]);
}


COR_TEST(resetBetweenRequests)
{
  corHttpConnPoolInit(&server, 1);

  CorHttpConn* connP = corHttpConnGet(&server, -1);

  for (int round = 0; round < 3; round++)
  {
    connP->bufUsed         = 10;
    connP->requestEnd      = 7;
    connP->headers         = 3;
    connP->uriParams       = 2;
    connP->bodyRefused     = true;
    connP->expectContinue  = true;
    connP->continueSent    = true;
    connP->body.s          = connP->buf;
    connP->body.len        = 3;
    COR_CHECK(corAlloc(&connP->alloc, 50000) != NULL);
    corHttpResponseStatus(connP, 200);
    corHttpResponseHeader(connP, "A", "b");
    corHttpResponseBody(connP, (char*) "body", 4);
    corHttpUpgrade(connP, (CorHttpUpgradeCb) 1, connP);

    corHttpConnReset(connP);
    COR_CHECK_INT(connP->bufUsed + connP->requestEnd + connP->headers + connP->uriParams + connP->statusCode + connP->respHeaders + connP->respBodyLen, 0);
    COR_CHECK((connP->body.s == NULL) && (connP->respBody == NULL) && (connP->upgradeCb == NULL) && (connP->upgradeCls == NULL));
    COR_CHECK((connP->bodyRefused == false) && (connP->expectContinue == false) && (connP->continueSent == false));
    COR_CHECK_INT(connP->contentLength, -1);
  }

  corHttpConnPut(&server, connP);
  corHttpConnPoolRelease(&server);
}


COR_TEST(bufferGrows)
{
  corHttpConnPoolInit(&server, 1);

  CorHttpConn* connP = corHttpConnGet(&server, -1);

  COR_CHECK_INT(corHttpConnBufGrow(&server, connP, 1024), CorHttpOk);
  COR_CHECK_INT(connP->bufSize, 8192);                                // there was room
  connP->bufUsed = 8000;
  connP->buf[7999] = 'z';
  COR_CHECK_INT(corHttpConnBufGrow(&server, connP, 1024), CorHttpOk);
  COR_CHECK_INT(connP->bufSize, 16384);
  COR_CHECK_INT(connP->buf[7999], 'z');
  COR_CHECK_INT(corHttpConnBufGrow(&server, connP, 100000), CorHttpOk);
  COR_CHECK_INT(connP->bufSize, 131072);

  corHttpConnPut(&server, connP);
  corHttpConnPoolRelease(&server);
}


//
// The buffer holds a request of the size of the cap, whatever the doubling makes of it - and no more
//
COR_TEST(bufferUpToTheCap)
{
  server.maxRequestSize = 20000;
  corHttpConnPoolInit(&server, 1);

  CorHttpConn* connP = corHttpConnGet(&server, -1);

  connP->bufUsed = 16000;
  COR_CHECK_INT(corHttpConnBufGrow(&server, connP, 1024), CorHttpOk);
  COR_CHECK(connP->bufSize > 20000);
  COR_CHECK(connP->bufSize < 20010);

  connP->bufUsed = 20000;                                             // all of the request: room to see that no more comes
  COR_CHECK_INT(corHttpConnBufGrow(&server, connP, 1024), CorHttpOk);
  COR_CHECK(connP->bufSize - connP->bufUsed >= 2);

  connP->bufUsed = connP->bufSize - 1;
  COR_CHECK_INT(corHttpConnBufGrow(&server, connP, 1024), CorHttpTooLarge);

  corHttpConnPut(&server, connP);
  corHttpConnPoolRelease(&server);
}


#if defined(__linux__)    // mocks
static size_t askedFor;

static void* askedAndNone(void* p, size_t size)
{
  (void) p;
  askedFor = size;
  return NULL;
}

static void* noCalloc(size_t n, size_t size)
{
  (void) n;
  (void) size;
  return NULL;
}

static void* noMalloc(size_t size)
{
  (void) size;
  return NULL;
}

COR_TEST(outOfMemory)
{
  callocMock = noCalloc;
  COR_CHECK_INT(corHttpConnPoolInit(&server, 1), CorHttpOutOfMemory);
  callocMock = NULL;

  corHttpConnPoolInit(&server, 1);
  mallocMock = noMalloc;
  COR_CHECK(corHttpConnGet(&server, -1) == NULL);
  mallocMock = NULL;

  CorHttpConn* connP = corHttpConnGet(&server, -1);                   // the slot is still there

  COR_CHECK(connP != NULL);
  reallocMock    = askedAndNone;
  connP->bufUsed = 8000;
  COR_CHECK_INT(corHttpConnBufGrow(&server, connP, 1024), CorHttpOutOfMemory);
  COR_CHECK_INT(askedFor, 16384);
  COR_CHECK_INT(connP->bufSize, 8192);
  reallocMock = NULL;

  corHttpConnPut(&server, connP);
  corHttpConnPoolRelease(&server);
}


//
// No cap: up to what an int counts
//
COR_TEST(bufferWithoutACap)
{
  corHttpConnPoolInit(&server, 1);

  CorHttpConn* connP = corHttpConnGet(&server, -1);

  reallocMock    = askedAndNone;
  connP->bufUsed = 0x60000000;
  connP->bufSize = 0x60000001;
  COR_CHECK_INT(corHttpConnBufGrow(&server, connP, 1024), CorHttpOutOfMemory);
  COR_CHECK_INT(askedFor, 0x7fffffff);
  server.maxRequestSize = INT_MAX;
  COR_CHECK_INT(corHttpConnBufGrow(&server, connP, 1024), CorHttpOutOfMemory);
  COR_CHECK_INT(askedFor, 0x7fffffff);
  connP->bufUsed = 0x7ffffffe;
  connP->bufSize = 0x7fffffff;
  COR_CHECK_INT(corHttpConnBufGrow(&server, connP, 1024), CorHttpTooLarge);
  reallocMock = NULL;

  corHttpConnPut(&server, connP);
  corHttpConnPoolRelease(&server);
}
#endif  // mocks
