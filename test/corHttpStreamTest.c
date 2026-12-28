//
// FILE            corHttpStreamTest.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
#include <fcntl.h>                      // fcntl, F_GETFD
#include <limits.h>                     // INT_MAX
#include <stdlib.h>                     // malloc, free
#include <string.h>                     // memcmp, memset
#include <unistd.h>                     // pipe, close

#include "corBase/corUnitTest.h"        // COR_TEST, COR_CHECK*
#include "corHttp/CorHttp.h"
#include "corHttp/corHttpInternal.h"    // CorHttpStream, corHttpStreamTake, corHttpBodyBusy, corHttpBodyRelease

#include "mocks.h"                      // callocMock, reallocMock


static CorHttpServer server;
static CorHttpConn*  connP;

static void someRequest(CorHttpConn* requestP)
{
  (void) requestP;
}

static CorHttpStream* streamStart(void)
{
  CorHttpListenOptions options = { NULL, false, true };

  COR_CHECK_INT(corHttpInitOptions(&server, 0, &options, 1, someRequest), CorHttpOk);
  connP = corHttpConnGet(&server, -1);
  return corHttpResponseStream(connP);
}


COR_TEST(fileReplaced)
{
  int aV[2];
  int bV[2];

  COR_CHECK_INT(pipe(aV) + pipe(bV), 0);
  corHttpConnPoolInit(&server, 1);
  connP = corHttpConnGet(&server, -1);

  COR_CHECK_INT(corHttpBodyBusy(connP), false);
  corHttpResponseFile(connP, aV[0], 3, 100);
  COR_CHECK_INT(connP->fileOffset, 3);
  COR_CHECK_INT(connP->fileLeft, 100);
  COR_CHECK_INT(corHttpBodyBusy(connP), true);

  corHttpResponseFile(connP, bV[0], 0, -5);                           // the first one is closed
  COR_CHECK_INT(fcntl(aV[0], F_GETFD, 0), -1);
  COR_CHECK_INT(connP->fileFd, bV[0]);
  COR_CHECK_INT(connP->fileLeft, 0);

  corHttpBodyRelease(connP);
  COR_CHECK_INT(fcntl(bV[0], F_GETFD, 0), -1);
  COR_CHECK_INT(corHttpBodyBusy(connP), false);
  close(aV[1]);
  close(bV[1]);
  corHttpConnPoolRelease(&server);
}


COR_TEST(writeAndTake)
{
  CorHttpStream* sP = streamStart();
  int            len;
  bool           ended;
  bool           overflow;

  COR_CHECK(corHttpResponseStream(connP) == NULL);                    // one a response
  COR_CHECK_INT(corHttpBodyBusy(connP), false);                       // not before its headers are out
  sP->started = true;
  COR_CHECK_INT(corHttpBodyBusy(connP), true);

  COR_CHECK_INT(corHttpStreamWrite(NULL, "a", 1), false);
  COR_CHECK_INT(corHttpStreamWrite(sP, "a", -1), false);
  COR_CHECK_INT(corHttpStreamWrite(sP, "", 0), true);
  COR_CHECK(server.streamHead == NULL);                               // nothing to wake the loop for

  COR_CHECK_INT(corHttpStreamWrite(sP, "abc", 3), true);
  COR_CHECK(server.streamHead == sP);
  COR_CHECK_INT(corHttpStreamWrite(sP, "de", 2), true);
  COR_CHECK((server.streamHead == sP) && (sP->next == NULL));         // queued once

  char* data = corHttpStreamTake(sP, &len, &ended, &overflow);
  COR_CHECK_INT(len, 5);
  COR_CHECK((data != NULL) && (memcmp(data, "abcde", 5) == 0));
  COR_CHECK((ended == false) && (overflow == false));
  free(data);

  data = corHttpStreamTake(sP, &len, &ended, &overflow);
  COR_CHECK((data == NULL) && (len == 0));

  char* big = (char*) malloc(100000);
  memset(big, 'x', 100000);
  COR_CHECK_INT(corHttpStreamWrite(sP, big, 100000), true);
  data = corHttpStreamTake(sP, &len, &ended, &overflow);
  COR_CHECK_INT(len, 100000);
  COR_CHECK((data != NULL) && (memcmp(data, big, 100000) == 0));
  free(data);
  free(big);

  corHttpStreamEnd(sP);
  corHttpStreamEnd(NULL);
  data = corHttpStreamTake(sP, &len, &ended, &overflow);              // the queue still holds it
  COR_CHECK(ended);
  COR_CHECK_INT(corHttpStreamWrite(sP, "a", 1), false);
  free(data);
  corHttpRelease(&server);
}


COR_TEST(tooFarBehind)
{
  CorHttpStream* sP  = streamStart();
  char*          big = (char*) calloc(1, COR_HTTP_STREAM_PENDING_MAX);
  int            len;
  bool           ended;
  bool           overflow;

  COR_CHECK_INT(corHttpStreamWrite(sP, big, COR_HTTP_STREAM_PENDING_MAX), true);
  COR_CHECK_INT(corHttpStreamWrite(sP, big, 1), false);
  COR_CHECK_INT(corHttpStreamWrite(sP, "", 0), false);
  free(corHttpStreamTake(sP, &len, &ended, &overflow));
  COR_CHECK(overflow);
  free(big);
  corHttpStreamEnd(sP);
  corHttpRelease(&server);
}


COR_TEST(hugeWrite)
{
  CorHttpStream* sP = streamStart();

  COR_CHECK_INT(corHttpStreamWrite(sP, "abc", 3), true);
  COR_CHECK_INT(corHttpStreamWrite(sP, "abc", INT_MAX), false);       // refused by its length: not a byte of it is read
  COR_CHECK(sP->overflow);
  corHttpStreamEnd(sP);
  corHttpRelease(&server);
}


COR_TEST(clientGone)
{
  CorHttpStream* sP = streamStart();

  corHttpConnPut(&server, connP);
  COR_CHECK_INT(corHttpStreamWrite(sP, "a", 1), false);
  corHttpStreamEnd(sP);                                               // the last one to hold it
  COR_CHECK(server.streamHead == NULL);
  corHttpRelease(&server);
}


#if defined(__linux__)    // mocks
static void* noCalloc(size_t n, size_t size)
{
  (void) n;
  (void) size;
  return NULL;
}

static void* noRealloc(void* p, size_t size)
{
  (void) p;
  (void) size;
  return NULL;
}

//
// false is "nothing more will reach the client": a write that is lost ends the stream, it does not leave a hole in it
//
COR_TEST(streamOutOfMemory)
{
  CorHttpStream* sP = streamStart();

  COR_CHECK_INT(corHttpStreamWrite(sP, "abc", 3), true);
  reallocMock = noRealloc;
  char big[8000] = { 0 };
  COR_CHECK_INT(corHttpStreamWrite(sP, big, sizeof(big)), false);
  reallocMock = NULL;
  COR_CHECK_INT(corHttpStreamWrite(sP, "def", 3), false);
  COR_CHECK(server.streamHead == sP);
  corHttpStreamEnd(sP);

  corHttpConnReset(connP);
  callocMock = noCalloc;
  COR_CHECK(corHttpResponseStream(connP) == NULL);
  callocMock = NULL;
  corHttpRelease(&server);
}
#endif  // mocks
