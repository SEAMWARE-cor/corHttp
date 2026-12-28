//
// FILE            corHttpConn.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// The connection pool.
//
// Every connection is allocated ONCE, at startup, and reused for the life of
// the process - accepting a connection takes one off a free list and closing it
// puts it back. A server that malloc'd a connection per accept would spend its
// day in the allocator under exactly the load it is meant to survive, and would
// fragment while doing it.
//
// The read buffer is part of that: it starts at COR_HTTP_INITIAL_BUF_SIZE and
// GROWS if a request needs it, but it is never shrunk back. A connection that
// once carried a large entity keeps the room for the next one, and the pool
// converges on the working set instead of oscillating around it.
//
#include <limits.h>                              // INT_MAX
#include <stdlib.h>                              // malloc, free, realloc
#include <string.h>                              // memset
#include <time.h>                                // clock_gettime
#include <unistd.h>                              // close

#include "corAlloc/corAllocBufferInit.h"         // corAllocBufferInit
#include "corAlloc/corAllocBufferReset.h"        // corAllocBufferReset

#include "corHttp/CorHttp.h"                     // CorHttpConn, CorHttpServer
#include "corHttp/corHttpInternal.h"             // Own interface



// -----------------------------------------------------------------------------
//
// corHttpNowMs - CLOCK_MONOTONIC milliseconds
//
// Monotonic and not realtime: the idle sweep measures an INTERVAL, and a
// realtime clock that steps backwards over an NTP correction would make every
// open connection look freshly active, or all of them look expired at once.
//
uint64_t corHttpNowMs(void)
{
  struct timespec ts;

  clock_gettime(CLOCK_MONOTONIC, &ts);

  return ((uint64_t) ts.tv_sec * 1000) + ((uint64_t) ts.tv_nsec / 1000000);
}



// -----------------------------------------------------------------------------
//
// corHttpConnPoolInit -
//
//
// ⭐ ONE allocation, and no slot touched: a slot is set up when a connection first needs it (connSlotSetup).
//
// The pool is reserved at start, so no request mallocs its machinery. But setting up every slot at start
// wrote 13.7 KB + an 8 KiB buffer per slot - 1024 slots, ~14 MB of page faults, ~3 ms of a broker's start
// (doc/performance.md, start-up). calloc's large block comes from the kernel already zeroed and is not
// written here, so its pages cost nothing until a connection uses them.
//
CorHttpStatus corHttpConnPoolInit(CorHttpServer* serverP, int size)
{
  serverP->connPool = (CorHttpConn*) calloc(size, sizeof(CorHttpConn));

  if (serverP->connPool == NULL)
    return CorHttpOutOfMemory;

  serverP->connPoolSize = size;
  serverP->connPoolUsed = 0;
  serverP->freeConns    = NULL;

  return CorHttpOk;
}



// -----------------------------------------------------------------------------
//
// connSlotSetup - the next slot never used, set up; NULL when every slot is (or its buffer cannot be had)
//
static CorHttpConn* connSlotSetup(CorHttpServer* serverP)
{
  if (serverP->connPoolUsed >= serverP->connPoolSize)
    return NULL;

  CorHttpConn* connP = &serverP->connPool[serverP->connPoolUsed];

  connP->buf = (char*) malloc(COR_HTTP_INITIAL_BUF_SIZE);
  if (connP->buf == NULL)
    return NULL;

  connP->bufSize = COR_HTTP_INITIAL_BUF_SIZE;
  connP->fd      = -1;
  connP->fileFd  = -1;                           // not 0: that is a file descriptor too
  connP->serverP = serverP;                      // the pool belongs to one loop for its whole life
  connP->state   = COR_HTTP_CONN_FREE;

  serverP->connPoolUsed++;
  return connP;
}



// -----------------------------------------------------------------------------
//
// corHttpConnPoolRelease -
//
void corHttpConnPoolRelease(CorHttpServer* serverP)
{
  if (serverP->connPool == NULL)
    return;

  for (int ix = 0; ix < serverP->connPoolUsed; ix++)
  {
    CorHttpConn* connP = &serverP->connPool[ix];

    if (connP->buf != NULL)
    {
      free(connP->buf);
      connP->buf = NULL;
    }

    if (connP->writeBuf != NULL)
    {
      free(connP->writeBuf);
      connP->writeBuf = NULL;
    }

    if (connP->fd != -1)
    {
      close(connP->fd);
      connP->fd = -1;
    }

    if (connP->state != COR_HTTP_CONN_FREE)       // the request still on it: a free one has none
    {
      corHttpBodyRelease(connP);
      corAllocBufferReset(&connP->alloc, false);
    }
  }

  free(serverP->connPool);

  serverP->connPool     = NULL;
  serverP->freeConns    = NULL;
  serverP->connPoolSize = 0;
  serverP->connPoolUsed = 0;
  serverP->activeConns  = 0;
}



// -----------------------------------------------------------------------------
//
// corHttpRequestClear - no request parsed: no slice into a buffer that the next read may move
//
void corHttpRequestClear(CorHttpConn* connP)
{
  connP->method.s           = NULL;
  connP->method.len         = 0;
  connP->path.s             = NULL;
  connP->path.len           = 0;
  connP->query.s            = NULL;
  connP->query.len          = 0;
  connP->version.s          = NULL;
  connP->version.len        = 0;
  connP->body.s             = NULL;
  connP->body.len           = 0;
  connP->headers            = 0;
  connP->uriParams          = 0;
  connP->headersTruncated   = false;
  connP->uriParamsTruncated = false;
  connP->contentLength      = -1;
  connP->bodyRefused        = false;
  connP->expectContinue     = false;
}



// -----------------------------------------------------------------------------
//
// corHttpConnReset - ready this connection for the NEXT request on it
//
// Not the same thing as returning it to the pool: the fd stays open, the read
// buffer keeps its capacity, and only the request and response state goes.
//
// corAllocBufferReset takes true here, and the flag is not decoration. With false
// it frees the blocks and leaves the list pointing at them, which is teardown;
// calling it that way in a loop double-frees on the second pass. This is a
// loop, once per request, for the life of the process.
//
void corHttpConnReset(CorHttpConn* connP)
{
  connP->bufUsed            = 0;

  corHttpRequestClear(connP);

  connP->scanned            = 0;
  connP->chunkScanned       = 0;
  connP->continueSent       = false;

  connP->statusCode         = 0;
  connP->respHeaders        = 0;
  connP->respBody           = NULL;
  connP->respBodyLen        = 0;

  connP->writeLen           = 0;
  connP->writePos           = 0;

  connP->requestEnd         = 0;
  connP->upgradeCb          = NULL;
  connP->upgradeCls         = NULL;

  corHttpBodyRelease(connP);                     // a file or a stream body, if the last response had one

  corAllocBufferReset(&connP->alloc, true);
}



// -----------------------------------------------------------------------------
//
// corHttpConnGet -
//
CorHttpConn* corHttpConnGet(CorHttpServer* serverP, int fd)
{
  CorHttpConn* connP = serverP->freeConns;

  if (connP != NULL)
    serverP->freeConns = connP->next;            // a slot used before
  else if ((connP = connSlotSetup(serverP)) == NULL)
    return NULL;                                 // pool exhausted - the caller closes the connection at once

  connP->next = NULL;

  connP->fd           = fd;
  connP->serverP      = serverP;
  connP->state        = COR_HTTP_CONN_READING;
  connP->keepAlive    = true;
  connP->requests     = 0;
  connP->userData     = NULL;
  connP->lastActivity = corHttpNowMs();
  connP->holdable     = false;
  connP->held         = false;
  connP->holdEnd      = false;
  connP->suspendedHere = false;
  connP->eventsMissed  = false;
  connP->armed         = 0;

  corAllocBufferInit(&connP->alloc, connP->allocBuf, sizeof(connP->allocBuf), 8 * 1024, NULL, "corHttp-conn");

  corHttpConnReset(connP);

  serverP->activeConns++;

  return connP;
}



// -----------------------------------------------------------------------------
//
// corHttpConnPut -
//
void corHttpConnPut(CorHttpServer* serverP, CorHttpConn* connP)
{
  if (connP->state == COR_HTTP_CONN_FREE)
    return;                                      // already returned; a double close would corrupt the free list

  corHttpBodyRelease(connP);                     // the file closed, the stream's writer told the client is gone

  if (connP->fd != -1)
  {
    close(connP->fd);
    connP->fd = -1;
  }

  //
  // false here and true in the reset above, and the asymmetry is the point:
  // this IS the teardown of that request's allocations, and the connection will
  // get a fresh corAllocBufferInit before it is used again.
  //
  corAllocBufferReset(&connP->alloc, false);

  if (connP->writeBuf != NULL)
  {
    free(connP->writeBuf);
    connP->writeBuf = NULL;
  }

  connP->writeLen = 0;
  connP->writePos = 0;
  connP->state    = COR_HTTP_CONN_FREE;

  connP->next        = serverP->freeConns;
  serverP->freeConns = connP;

  serverP->activeConns--;
}



// -----------------------------------------------------------------------------
//
// corHttpConnBufGrow - room for 'need' more bytes, plus one for the terminator
//
// Doubling rather than growing by 'need': a body arriving in 1500-byte TCP
// segments would otherwise realloc once per segment, which is O(n^2) copying
// for a large entity.
//
// Up to the cap, plus two: a request of exactly that size leaves room to see
// that nothing follows it, and for the terminator. There the room is what is
// left of it; CorHttpTooLarge once it is all used.
//
CorHttpStatus corHttpConnBufGrow(CorHttpServer* serverP, CorHttpConn* connP, int need)
{
  int64_t required = (int64_t) connP->bufUsed + need + 1;      // +1: the body's NUL, written past bufUsed
  int64_t max      = (serverP->maxRequestSize > 0) ? (int64_t) serverP->maxRequestSize + 2 : INT_MAX;

  if (max > INT_MAX)
    max = INT_MAX;

  if (required > max)
    required = max;

  if (required <= connP->bufSize)
    return (connP->bufSize - connP->bufUsed > 1) ? CorHttpOk : CorHttpTooLarge;

  int64_t newSize = connP->bufSize;

  while (newSize < required)
    newSize *= 2;

  if (newSize > max)
    newSize = max;

  char* newBuf = (char*) realloc(connP->buf, newSize);

  if (newBuf == NULL)
    return CorHttpOutOfMemory;

  connP->buf     = newBuf;
  connP->bufSize = (int) newSize;

  return CorHttpOk;
}
