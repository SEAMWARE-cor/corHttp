//
// FILE            corHttpResponseTest.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
#include <errno.h>                      // errno, EAGAIN, EINTR
#include <limits.h>                     // INT_MAX
#include <stdio.h>                      // snprintf
#include <string.h>                     // memcpy, memmove, strstr, strlen
#include <sys/socket.h>                 // socketpair
#include <time.h>                       // time_t
#include <unistd.h>                     // pipe, read, close

#include "corBase/corUnitTest.h"        // COR_TEST, COR_CHECK*
#include "corHttp/CorHttp.h"
#include "corHttp/corHttpInternal.h"    // corHttpResponseRender, corHttpContinueSend, corHttpConn*

#include "mocks.h"                      // timeMock, sendMock, mallocMock


static CorHttpServer server;
static CorHttpConn*  connP = NULL;


//
// request - a connection with a request on it
//
static void request(const char* text)
{
  if (connP == NULL)
  {
    corHttpConnPoolInit(&server, 1);
    connP = corHttpConnGet(&server, -1);
  }
  else
    corHttpConnReset(connP);

  connP->keepAlive = true;
  memcpy(connP->buf, text, strlen(text));
  connP->bufUsed = strlen(text);
  COR_CHECK_INT(corHttpParse(connP), CorHttpOk);
}


//
// rendered - the response as it is written, without its Date line, that is where it is to be
//
static const char* rendered(void)
{
  static char out[8192];

  COR_CHECK_INT(corHttpResponseRender(connP), CorHttpOk);
  COR_CHECK_INT(connP->writePos, 0);
  memcpy(out, connP->writeBuf, connP->writeLen);
  out[connP->writeLen] = 0;

  char* date = strstr(out, "\r\nDate: ");

  if (COR_CHECK((date != NULL) && (date == strstr(out, "\r\n")) && (strlen(date) >= 39) && (memcmp(&date[33], " GMT\r\n", 6) == 0)) == true)
    memmove(&date[2], &date[39], strlen(&date[39]) + 1);

  return out;
}

static const char* answer(const char* text, int status, const char* body)
{
  request(text);
  corHttpResponseStatus(connP, status);
  if (body != NULL)
    corHttpResponseBody(connP, (char*) body, strlen(body));
  return rendered();
}

#define GET    "GET / HTTP/1.1\r\n\r\n"
#define HEAD   "HEAD / HTTP/1.1\r\n\r\n"
#define CLOSE  "GET / HTTP/1.1\r\nConnection: close\r\n\r\n"
#define GET10  "GET / HTTP/1.0\r\n\r\n"


COR_TEST(render)
{
  request(GET);
  corHttpResponseStatus(connP, 200);
  corHttpResponseHeader(connP, "Content-Type", "application/json");
  corHttpResponseHeader(connP, "Empty", "");
  corHttpResponseBody(connP, (char*) "{\"a\":1}", 7);
  COR_CHECK_STR(rendered(), "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nEmpty: \r\nContent-Length: 7\r\n\r\n{\"a\":1}");

  COR_CHECK_STR(answer(GET,   201, NULL),  "HTTP/1.1 201 Created\r\nContent-Length: 0\r\n\r\n");
  COR_CHECK_STR(answer(GET,   204, NULL),  "HTTP/1.1 204 No Content\r\n\r\n");
  COR_CHECK_STR(answer(CLOSE, 200, "ab"),  "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 2\r\n\r\nab");
  COR_CHECK_STR(answer(GET10, 200, "ab"),  "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 2\r\n\r\nab");
  COR_CHECK_STR(answer(HEAD,  200, "ab"),  "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\n");
  COR_CHECK_STR(answer(GET,   0,   "ab"),  "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 2\r\n\r\nab");   // no status set
  COR_CHECK_STR(answer(GET,   101, NULL),  "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\n\r\n");
  COR_CHECK_STR(answer(CLOSE, 101, NULL),  "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\n\r\n");
}


//
// RFC 9110 6.4.1: these have no body - bytes behind their headers are the start of the next response to the client
//
COR_TEST(statusWithoutBody)
{
  COR_CHECK_STR(answer(GET, 204, "body"), "HTTP/1.1 204 No Content\r\n\r\n");
  COR_CHECK_STR(answer(GET, 101, "body"), "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\n\r\n");
  COR_CHECK_STR(answer(GET, 304, "body"), "HTTP/1.1 304 Not Modified\r\n\r\n");
}


COR_TEST(badBody)
{
  request(GET);
  corHttpResponseStatus(connP, 200);
  corHttpResponseBody(connP, (char*) "body", -1);
  COR_CHECK_STR(rendered(), "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");

  request(GET);
  corHttpResponseStatus(connP, 200);
  corHttpResponseBody(connP, NULL, 10);
  COR_CHECK_STR(rendered(), "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
}


COR_TEST(reasonPhrases)
{
  struct { int status; const char* phrase; } v[] =
  {
    { 200, "OK" }, { 201, "Created" }, { 202, "Accepted" }, { 206, "Partial Content" }, { 207, "Multi-Status" }, { 400, "Bad Request" },
    { 401, "Unauthorized" }, { 403, "Forbidden" }, { 404, "Not Found" }, { 405, "Method Not Allowed" }, { 406, "Not Acceptable" }, { 409, "Conflict" },
    { 411, "Length Required" }, { 413, "Content Too Large" }, { 415, "Unsupported Media Type" }, { 416, "Range Not Satisfiable" }, { 422, "Unprocessable Content" },
    { 431, "Request Header Fields Too Large" }, { 500, "Internal Server Error" }, { 501, "Not Implemented" }, { 502, "Bad Gateway" },
    { 503, "Service Unavailable" }, { 504, "Gateway Timeout" }, { 508, "Loop Detected" }, { 299, "Unknown" }, { 999, "Unknown" }, { INT_MAX, "Unknown" }
  };

  for (unsigned int ix = 0; ix < sizeof(v) / sizeof(v[0]); ix++)
  {
    char expected[128];

    snprintf(expected, sizeof(expected), "HTTP/1.1 %d %s\r\nContent-Length: 0\r\n\r\n", v[ix].status, v[ix].phrase);
    COR_CHECK_STR(answer(GET, v[ix].status, NULL), expected);
  }

  COR_CHECK_STR(answer(GET, 100, NULL), "HTTP/1.1 100 Continue\r\n\r\n");
}


COR_TEST(headerLimit)
{
  request(GET);
  corHttpResponseStatus(connP, 200);
  for (int ix = 0; ix < COR_HTTP_MAX_HEADERS; ix++)
    corHttpResponseHeader(connP, "H", "v");
  corHttpResponseHeader(connP, "One-More", "v");
  COR_CHECK_INT(connP->respHeaders, COR_HTTP_MAX_HEADERS);
  COR_CHECK(strstr(rendered(), "One-More") == NULL);
}


COR_TEST(file)
{
  const char* requestV[] = { GET, HEAD };
  int         fds[2];

  for (int ix = 0; ix < 2; ix++)
  {
    COR_CHECK_INT(pipe(fds), 0);
    request(requestV[ix]);
    corHttpResponseStatus(connP, 200);
    corHttpResponseBody(connP, (char*) "not this", 8);
    corHttpResponseFile(connP, fds[0], 0, 9223372036854775807LL);
    COR_CHECK_STR(rendered(), "HTTP/1.1 200 OK\r\nContent-Length: 9223372036854775807\r\n\r\n");
    COR_CHECK_INT(connP->fileFd, (ix == 0) ? fds[0] : -1);            // a HEAD is done with it
    close(fds[1]);
  }

  int noBodyV[] = { 204, 304, 101 };

  for (int ix = 0; ix < 3; ix++)
  {
    COR_CHECK_INT(pipe(fds), 0);
    request(GET);
    corHttpResponseStatus(connP, noBodyV[ix]);
    corHttpResponseFile(connP, fds[0], 0, 5);
    COR_CHECK(strstr(rendered(), "Content-Length") == NULL);
    COR_CHECK_INT(connP->fileFd, -1);
    close(fds[1]);
  }
}


COR_TEST(stream)
{
  CorHttpStream* streamP;

  request(GET);
  corHttpResponseStatus(connP, 200);
  streamP = corHttpResponseStream(connP);
  COR_CHECK_STR(rendered(), "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n");
  COR_CHECK(streamP->chunked && connP->keepAlive && (connP->streamP == streamP));
  corHttpStreamEnd(streamP);

  request(GET10);
  corHttpResponseStatus(connP, 200);
  streamP = corHttpResponseStream(connP);
  COR_CHECK_STR(rendered(), "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n");
  COR_CHECK((streamP->chunked == false) && (connP->keepAlive == false));
  corHttpStreamEnd(streamP);

  request("GET / HTTP/1.0\r\nConnection: keep-alive\r\n\r\n");           // the end of the body is the end of the connection
  corHttpResponseStatus(connP, 200);
  streamP = corHttpResponseStream(connP);
  COR_CHECK_STR(rendered(), "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n");
  corHttpStreamEnd(streamP);

  request(HEAD);
  corHttpResponseStatus(connP, 200);
  streamP = corHttpResponseStream(connP);
  COR_CHECK_STR(rendered(), "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n");
  COR_CHECK(connP->streamP == NULL);
  COR_CHECK_INT(corHttpStreamWrite(streamP, "a", 1), false);
  corHttpStreamEnd(streamP);

  corHttpConnReset(connP);                                            // the streams of the first three are still queued
  corHttpRelease(&server);
}


COR_TEST(continueSend)
{
  int  fds[2];
  char buf[100];

  COR_CHECK_INT(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  request(GET);
  connP->fd = fds[0];
  COR_CHECK_INT(corHttpContinueSend(connP), CorHttpOk);

  ssize_t n = read(fds[1], buf, sizeof(buf) - 1);
  COR_CHECK_INT(n, 25);
  buf[(n > 0) ? n : 0] = 0;
  COR_CHECK_STR(buf, "HTTP/1.1 100 Continue\r\n\r\n");

  close(fds[1]);
  COR_CHECK_INT(corHttpContinueSend(connP), CorHttpError);            // the client is gone
  close(fds[0]);
  connP->fd = -1;
}


#if defined(__linux__)    // mocks
static time_t now;

static time_t atNow(time_t* timeP)
{
  if (timeP != NULL)
    *timeP = now;
  return now;
}

COR_TEST(date)
{
  struct { time_t time; const char* date; } v[] =
  {
    { 0,          "Date: Thu, 01 Jan 1970 00:00:00 GMT\r\n" }, { 784111777,  "Date: Sun, 06 Nov 1994 08:49:37 GMT\r\n" },
    { 1709164800, "Date: Thu, 29 Feb 2024 00:00:00 GMT\r\n" }, { 1798761599, "Date: Thu, 31 Dec 2026 23:59:59 GMT\r\n" }
  };

  timeMock = atNow;
  for (unsigned int ix = 0; ix < sizeof(v) / sizeof(v[0]); ix++)
  {
    now = v[ix].time;
    request(GET);
    COR_CHECK_INT(corHttpResponseRender(connP), CorHttpOk);
    connP->writeBuf[connP->writeLen - 1] = 0;
    COR_CHECK(strstr(connP->writeBuf, v[ix].date) != NULL);
  }
}


static void* noMemory(size_t size)
{
  (void) size;
  return NULL;
}

COR_TEST(renderOutOfMemory)
{
  request(GET);
  mallocMock = noMemory;
  COR_CHECK_INT(corHttpResponseRender(connP), CorHttpOutOfMemory);
  mallocMock = NULL;
  COR_CHECK(connP->writeBuf == NULL);

  corHttpResponseBody(connP, connP->buf, INT_MAX - 10);               // with its headers more than an int counts
  COR_CHECK_INT(corHttpResponseRender(connP), CorHttpTooLarge);
}


//
// sendScripted - what send() does, one character a call: 'i' interrupted, 'a' would block, 'e' an error, a digit: takes that many
//
static const char* script;
static char        sent[200];
static int         sentLen;

static ssize_t sendScripted(int fd, const void* buf, size_t size, int flags)
{
  (void) fd;
  (void) size;
  (void) flags;

  char c = *script++;

  if ((c >= '1') && (c <= '9'))
  {
    memcpy(&sent[sentLen], buf, c - '0');
    sentLen += c - '0';
    return c - '0';
  }

  errno = (c == 'i') ? EINTR : (c == 'a') ? EAGAIN : EIO;
  return -1;
}

static CorHttpStatus continueScripted(const char* text)
{
  script  = text;
  sentLen = 0;
  request(GET);

  CorHttpStatus s = corHttpContinueSend(connP);

  COR_CHECK_INT(*script, 0);                                          // all of it used
  return s;
}


COR_TEST(continueSendInPieces)
{
  sendMock = sendScripted;
  COR_CHECK_INT(continueScripted("9i97"), CorHttpOk);
  COR_CHECK_INT(sentLen, 25);
  COR_CHECK(memcmp(sent, "HTTP/1.1 100 Continue\r\n\r\n", 25) == 0);
  COR_CHECK_INT(continueScripted("a"),  CorHttpAgain);                // nothing of it is out: the client goes on without it
  COR_CHECK_INT(continueScripted("9a"), CorHttpError);                // half of it is out: nothing can follow
  COR_CHECK_INT(continueScripted("9e"), CorHttpError);
}
#endif  // mocks
