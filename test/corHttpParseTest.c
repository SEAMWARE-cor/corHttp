//
// FILE            corHttpParseTest.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
#include <stdio.h>                      // snprintf
#include <stdlib.h>                     // malloc, free
#include <string.h>                     // memcpy, memmove, memset, strlen

#include "corBase/corUnitTest.h"        // COR_TEST, COR_CHECK*
#include "corHttp/CorHttp.h"
#include "corHttp/corHttpInternal.h"    // corHttpParse, corHttpConnGet, corHttpConnReset, ...

#include "mocks.h"                      // callocMock


static CorHttpServer  server;
static CorHttpConn*   connP = NULL;


//
// connGive - a connection as the loop has it before its next request
//
static void connGive(void)
{
  if (connP == NULL)
  {
    corHttpConnPoolInit(&server, 1);
    connP = corHttpConnGet(&server, -1);
  }
  else
  {
    corHttpConnReset(connP);
    connP->keepAlive = true;
  }
}


//
// received - 'len' bytes of the request have arrived in all: they are at a new address, in a block of the size that the
// loop guarantees (one byte of room behind them), so that a read or a write outside of it is seen
//
static void received(const char* request, int already, int len)
{
  char* buf = (char*) malloc(len + 1);

  memcpy(buf, connP->buf, already);
  memcpy(&buf[already], &request[already], len - already);
  buf[len] = (char) 0xEE;
  free(connP->buf);

  connP->buf     = buf;
  connP->bufSize = len + 1;
  connP->bufUsed = len;
}


static CorHttpStatus parseN(const char* request, int len)
{
  connGive();
  received(request, 0, len);
  return corHttpParse(connP);
}

static CorHttpStatus parse(const char* request)
{
  return parseN(request, strlen(request));
}


//
// parsed - a request in one text: "METHOD path ?query version {key:value}... [body]"
//
static const char* parsed(void)
{
  static char out[4096];
  int         len;

  len = snprintf(out, sizeof(out), "%s %s", connP->method.s, connP->path.s);
  if (connP->query.s != NULL)
    len += snprintf(&out[len], sizeof(out) - len, " ?%s", connP->query.s);
  len += snprintf(&out[len], sizeof(out) - len, " %s", connP->version.s);
  for (int ix = 0; ix < connP->headers; ix++)
    len += snprintf(&out[len], sizeof(out) - len, " {%s:%s}", connP->header[ix].key.s, connP->header[ix].value.s);
  if (connP->body.s != NULL)
    len += snprintf(&out[len], sizeof(out) - len, " [%s]", connP->body.s);

  return out;
}


//
// sliceCheck - a slice is inside of the read buffer, and terminated
//
static void sliceCheck(CorHttpSlice* sliceP)
{
  if (sliceP->s == NULL)
    return;

  COR_CHECK((sliceP->len >= 0) && (sliceP->s >= connP->buf) && (sliceP->s + sliceP->len < connP->buf + connP->bufSize));
  COR_CHECK_INT(sliceP->s[sliceP->len], 0);
}

static void slicesCheck(void)
{
  sliceCheck(&connP->method);
  sliceCheck(&connP->path);
  sliceCheck(&connP->query);
  sliceCheck(&connP->version);
  sliceCheck(&connP->body);
  for (int ix = 0; ix < connP->headers; ix++)
  {
    sliceCheck(&connP->header[ix].key);
    sliceCheck(&connP->header[ix].value);
  }
  for (int ix = 0; ix < connP->uriParams; ix++)
  {
    COR_CHECK_INT(connP->uriParam[ix].key.s[connP->uriParam[ix].key.len], 0);
    COR_CHECK_INT(connP->uriParam[ix].value.s[connP->uriParam[ix].value.len], 0);
  }
  COR_CHECK((connP->requestEnd > 0) && (connP->requestEnd <= connP->bufUsed));
}


COR_TEST(get)
{
  COR_CHECK_INT(parse("GET /v1/buildings?type=Office&limit=5&count HTTP/1.1\r\nHost: localhost:1026\r\nAccept: */*\r\n\r\n"), CorHttpOk);
  COR_CHECK_STR(parsed(), "GET /v1/buildings ?type=Office&limit=5&count HTTP/1.1 {Host:localhost:1026} {Accept:*/*}");
  slicesCheck();
  COR_CHECK_INT(connP->method.len, 3);
  COR_CHECK_INT(connP->path.len, 13);
  COR_CHECK_INT(connP->query.len, 25);
  COR_CHECK_INT(connP->version.len, 8);
  COR_CHECK_INT(connP->contentLength, -1);
  COR_CHECK_INT(connP->requestEnd, connP->bufUsed);
  COR_CHECK(connP->keepAlive);
  COR_CHECK(connP->body.s == NULL);

  COR_CHECK_STR(corHttpHeader(connP, "accept"), "*/*");
  COR_CHECK_STR(corHttpHeader(connP, "HOST"), "localhost:1026");
  COR_CHECK_STR(corHttpHeader(connP, "Hos"), NULL);
  COR_CHECK_STR(corHttpHeader(connP, "Content-Length"), NULL);

  COR_CHECK_INT(connP->uriParams, 3);
  COR_CHECK_STR(corHttpUriParam(connP, "type"), "Office");
  COR_CHECK_STR(corHttpUriParam(connP, "limit"), "5");
  COR_CHECK_STR(corHttpUriParam(connP, "count"), "");
  COR_CHECK_STR(corHttpUriParam(connP, "Type"), NULL);
  COR_CHECK_STR(corHttpUriParam(connP, "typ"), NULL);
}


COR_TEST(postWithBody)
{
  COR_CHECK_INT(parse("POST /v1/buildings HTTP/1.1\r\nHost: h\r\nContent-Length: 7\r\n\r\n{\"a\":1}"), CorHttpOk);
  COR_CHECK_STR(parsed(), "POST /v1/buildings HTTP/1.1 {Host:h} {Content-Length:7} [{\"a\":1}]");
  slicesCheck();
  COR_CHECK_INT(connP->body.len, 7);
  COR_CHECK_INT(connP->contentLength, 7);
  COR_CHECK_INT(connP->requestEnd, connP->bufUsed);
}


COR_TEST(emptyBody)
{
  COR_CHECK_INT(parse("POST / HTTP/1.1\r\ncontent-length:0\r\n\r\n"), CorHttpOk);
  COR_CHECK_INT(connP->contentLength, 0);
  COR_CHECK(connP->body.s == NULL);
  COR_CHECK_INT(parse("POST / HTTP/1.1\r\nContent-Length: 0005 \t\r\n\r\nabcde"), CorHttpOk);
  COR_CHECK_INT(connP->contentLength, 5);
  COR_CHECK_STR(connP->body.s, "abcde");
}


COR_TEST(bareLineFeeds)
{
  COR_CHECK_INT(parse("POST /a?b=c HTTP/1.1\nHost: h\nA:1\nContent-Length: 2\n\nxy"), CorHttpOk);
  COR_CHECK_STR(parsed(), "POST /a ?b=c HTTP/1.1 {Host:h} {A:1} {Content-Length:2} [xy]");
  slicesCheck();
  COR_CHECK_INT(parse("GET / HTTP/1.1\r\nHost: h\n\r\n"), CorHttpOk);
  COR_CHECK_INT(parse("GET / HTTP/1.1\nHost: h\r\n\n"), CorHttpOk);
  COR_CHECK_INT(connP->headers, 1);
}


COR_TEST(noHeaders)
{
  COR_CHECK_INT(parse("GET / HTTP/1.1\r\n\r\n"), CorHttpOk);
  COR_CHECK_STR(parsed(), "GET / HTTP/1.1");
  slicesCheck();
  COR_CHECK_INT(parse("GET /x\r\n\r\n"), CorHttpOk);                  // no version
  COR_CHECK_STR(parsed(), "GET /x ");
  COR_CHECK_INT(parse("GET /x?y\n\n"), CorHttpOk);
  COR_CHECK_STR(parsed(), "GET /x ?y ");
}


COR_TEST(contentLengthInAnotherPlace)
{
  COR_CHECK_INT(parse("GET /?Content-Length:5 HTTP/1.1\r\nX: Content-Length: 5\r\nX-Content-Length: 5\r\nContent-Length-X: 5\r\n\r\n"), CorHttpOk);
  COR_CHECK_INT(connP->contentLength, -1);
}


COR_TEST(uriParamLimit)
{
  char request[2048];
  int  len = snprintf(request, sizeof(request), "GET /?");

  for (int ix = 0; ix < COR_HTTP_MAX_URI_PARAMS; ix++)
    len += snprintf(&request[len], sizeof(request) - len, "%sp%d=%d", (ix == 0) ? "" : "&", ix, ix);

  snprintf(&request[len], sizeof(request) - len, " HTTP/1.1\r\n\r\n");
  COR_CHECK_INT(parse(request), CorHttpOk);
  COR_CHECK_INT(connP->uriParams, COR_HTTP_MAX_URI_PARAMS);
  COR_CHECK(connP->uriParamsTruncated == false);
  COR_CHECK_STR(corHttpUriParam(connP, "p31"), "31");

  snprintf(&request[len], sizeof(request) - len, "&more=1 HTTP/1.1\r\n\r\n");
  COR_CHECK_INT(parse(request), CorHttpOk);
  COR_CHECK_INT(connP->uriParams, COR_HTTP_MAX_URI_PARAMS);
  COR_CHECK(connP->uriParamsTruncated);
}


COR_TEST(uriParams)
{
  COR_CHECK_INT(parse("GET /?a=1&b&c=&=d&&e=f=g&h=%26%3D&i HTTP/1.1\r\n\r\n"), CorHttpOk);
  COR_CHECK_INT(connP->uriParams, 8);
  COR_CHECK_STR(corHttpUriParam(connP, "a"), "1");
  COR_CHECK_STR(corHttpUriParam(connP, "b"), "");
  COR_CHECK_STR(corHttpUriParam(connP, "c"), "");
  COR_CHECK_STR(corHttpUriParam(connP, ""),  "d");
  COR_CHECK_STR(corHttpUriParam(connP, "e"), "f=g");
  COR_CHECK_STR(corHttpUriParam(connP, "h"), "%26%3D");               // not decoded
  COR_CHECK_STR(corHttpUriParam(connP, "i"), "");
  COR_CHECK_STR(connP->query.s, "a=1&b&c=&=d&&e=f=g&h=%26%3D&i");     // as it came

  COR_CHECK_INT(parse("GET /? HTTP/1.1\r\n\r\n"), CorHttpOk);
  COR_CHECK_INT(connP->uriParams, 0);
  COR_CHECK_STR(connP->query.s, "");
}


#if defined(__linux__)    // mocks
static void* noMemory(size_t n, size_t size)
{
  (void) n;
  (void) size;
  return NULL;
}

COR_TEST(uriParamsOutOfMemory)
{
  static char request[20000];
  int         len = snprintf(request, sizeof(request), "GET /?a=");

  memset(&request[len], 'x', 10000);                                  // more than the connection's own arena: calloc
  snprintf(&request[len + 10000], sizeof(request) - len - 10000, " HTTP/1.1\r\n\r\n");

  connGive();
  received(request, 0, strlen(request));
  callocMock = noMemory;
  COR_CHECK_INT(corHttpParse(connP), CorHttpOk);
  callocMock = NULL;
  COR_CHECK_INT(connP->uriParams, 0);
  COR_CHECK(connP->uriParamsTruncated);
  COR_CHECK_INT(connP->query.len, 10002);                             // the query itself is there
}
#endif  // mocks
