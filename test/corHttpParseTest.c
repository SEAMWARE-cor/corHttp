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


COR_TEST(theRequestEndsBeforeTheBytesBehindIt)
{
  const char* get  = "GET / HTTP/1.1\r\nHost: h\r\n\r\n";
  const char* post = "POST / HTTP/1.1\r\nContent-Length: 3\r\n\r\nabc";
  char        both[256];

  snprintf(both, sizeof(both), "%sextra", get);
  COR_CHECK_INT(parse(both), CorHttpOk);
  COR_CHECK_INT(connP->requestEnd, strlen(get));
  COR_CHECK_STR(parsed(), "GET / HTTP/1.1 {Host:h}");

  snprintf(both, sizeof(both), "%s%s", post, get);
  COR_CHECK_INT(parse(both), CorHttpOk);
  COR_CHECK_INT(connP->bufUsed - connP->requestEnd, strlen(get));     // and none of them is lost to the body's terminator
  COR_CHECK(memcmp(&connP->buf[connP->requestEnd], get, strlen(get)) == 0);
  COR_CHECK_STR(parsed(), "POST / HTTP/1.1 {Content-Length:3} [abc]");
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


//
// The request line: three parts, one version that this server speaks
//
COR_TEST(requestLine)
{
  const char* badV[] = { "GET", "", " / HTTP/1.1", "GET / HTTP/2.0", "GET / HTTP/1.x", "GET / HTTP/1.10", "GET / http/1.1", "GET / HTTP/1",
                         "GET /a b HTTP/1.1", "GET / HTTP/1.1 HTTP/1.1", "GET /a?b c HTTP/1.1", "GET / FTP", ":" };
  char        request[256];

  for (unsigned int ix = 0; ix < sizeof(badV) / sizeof(badV[0]); ix++)
  {
    snprintf(request, sizeof(request), "%s\r\nHost: h\r\n\r\n", badV[ix]);
    if (COR_CHECK_INT(parse(request), CorHttpParseError) == false)
      COR_CHECK_STR(badV[ix], "refused");
  }

  COR_CHECK_INT(parse("GET   /a   HTTP/1.1  \r\n\r\n"), CorHttpOk);
  COR_CHECK_STR(parsed(), "GET /a HTTP/1.1");
  COR_CHECK_INT(parse("GET /a?x=? HTTP/1.0\r\n\r\n"), CorHttpOk);
  COR_CHECK_STR(parsed(), "GET /a ?x=? HTTP/1.0");
  COR_CHECK(connP->keepAlive == false);
}


COR_TEST(emptyLinesAhead)
{
  COR_CHECK_INT(parse("\r\n"), CorHttpAgain);
  COR_CHECK_INT(parse("\r\n\n\r"), CorHttpAgain);
  COR_CHECK_INT(parse("\r\n\n\r\nPOST / HTTP/1.1\r\nContent-Length: 2\r\n\r\nab"), CorHttpOk);
  COR_CHECK_STR(parsed(), "POST / HTTP/1.1 {Content-Length:2} [ab]");
  COR_CHECK_INT(connP->requestEnd, connP->bufUsed);
}


COR_TEST(headerValues)
{
  COR_CHECK_INT(parse("GET / HTTP/1.1\r\nA:\r\nB: \t \r\nC: \t c c \t\r\nD:d:e\r\nE: caf\xC3\xA9\r\n\r\n"), CorHttpOk);
  COR_CHECK_STR(parsed(), "GET / HTTP/1.1 {A:} {B:} {C:c c} {D:d:e} {E:caf\xC3\xA9}");
  slicesCheck();
  COR_CHECK_INT(connP->header[2].value.len, 3);
}


//
// RFC 9112 5.1 and 5.2: no white space before the colon, no folded line; and names are tokens
//
COR_TEST(headerLines)
{
  const char* badV[] = { "Content-Length : 5", "Host\t: h", "A: b\r\n c", "A: b\r\n\tc", " A: b", "no colon", ": b", "A B: c", "A\x01: b", "\xC3\xA9: b", "(A): b" };
  char        request[256];

  for (unsigned int ix = 0; ix < sizeof(badV) / sizeof(badV[0]); ix++)
  {
    snprintf(request, sizeof(request), "POST / HTTP/1.1\r\n%s\r\n\r\nabcde", badV[ix]);
    if (COR_CHECK_INT(parse(request), CorHttpParseError) == false)
      COR_CHECK_STR(badV[ix], "refused");
  }

  COR_CHECK_INT(parse("GET / HTTP/1.1\r\na!#$%&'*+-.^_`|~09AZz: b\r\n\r\n"), CorHttpOk);
}


//
// RFC 9110 5.5: a CR that ends no line, and a NUL, are refused wherever they are
//
COR_TEST(carriageReturnAndNul)
{
  static const char good[] = "GET /path?q HTTP/1.1\r\nHost: h\r\nA: value\r\n\r\n";
  int               len    = sizeof(good) - 1;
  char              request[sizeof(good) + 1];

  for (int at = 0; at < len - 4; at++)
  {
    if (good[at] == '\n')
      continue;

    for (int cr = 0; cr < 2; cr++)
    {
      memcpy(request, good, at);
      request[at] = (cr == 1) ? '\r' : 0;
      memcpy(&request[at + 1], &good[at], len - at);
      if (COR_CHECK_INT(parseN(request, len + 1), CorHttpParseError) == false)
        COR_CHECK_INT(at, -1);
    }
  }
}


//
// Content-Length is digits, once - or the same twice
//
COR_TEST(contentLengthRefused)
{
  const char* badV[] = { "+5", "-5", "", " ", "5a", "0x5", "5 5", "5,5", "5, 5", "5;", "five", "5.0", "\"5\"", "5\r\nContent-Length: 6", "0\r\nContent-Length: 5",
                         "5\r\ncontent-length: 0", "5\r\nContent-Length: +5", "5\r\nContent-Length:" };
  char        request[256];

  for (unsigned int ix = 0; ix < sizeof(badV) / sizeof(badV[0]); ix++)
  {
    snprintf(request, sizeof(request), "POST / HTTP/1.1\r\nHost: h\r\nContent-Length: %s\r\n\r\nabcdef", badV[ix]);
    if (COR_CHECK_INT(parse(request), CorHttpParseError) == false)
      COR_CHECK_STR(badV[ix], "refused");
  }

  COR_CHECK_INT(parse("POST / HTTP/1.1\r\nContent-Length: 5\r\nContent-Length: 5\r\n\r\nabcde"), CorHttpOk);
  COR_CHECK_STR(connP->body.s, "abcde");
}


COR_TEST(contentLengthInAnotherPlace)
{
  COR_CHECK_INT(parse("GET /?Content-Length:5 HTTP/1.1\r\nX: Content-Length: 5\r\nX-Content-Length: 5\r\nContent-Length-X: 5\r\n\r\n"), CorHttpOk);
  COR_CHECK_INT(connP->contentLength, -1);
}


COR_TEST(contentLengthHuge)
{
  const char* hugeV[] = { "2147483647", "2147483648", "4294967301", "9999999999", "18446744073709551621", "99999999999999999999999999999999999999" };
  char        request[256];

  for (unsigned int ix = 0; ix < sizeof(hugeV) / sizeof(hugeV[0]); ix++)
  {
    snprintf(request, sizeof(request), "POST / HTTP/1.1\r\nContent-Length: %s\r\n\r\nabcdef", hugeV[ix]);

    connGive();
    server.maxRequestSize = 0;                                        // no cap: more than can be held
    COR_CHECK_INT(parse(request), CorHttpTooLarge);

    server.maxRequestSize = 1000;
    COR_CHECK_INT(parse(request), CorHttpOk);
    COR_CHECK(connP->bodyRefused);
    COR_CHECK(connP->keepAlive == false);
    COR_CHECK(connP->contentLength > 1000);
    COR_CHECK(connP->body.s == NULL);
  }
}


//
// A body over the cap is announced and never read: whatever the client says, the connection ends with the answer
//
COR_TEST(bodyRefused)
{
  connGive();
  server.maxRequestSize = 100;
  COR_CHECK_INT(parse("POST /a HTTP/1.1\r\nContent-Length: 60\r\n\r\n"), CorHttpAgain);
  COR_CHECK_INT(parse("POST /a HTTP/1.1\r\nContent-Length: 61\r\n\r\n"), CorHttpTooLarge);     // with its header section: 101
  COR_CHECK_INT(parse("POST /a HTTP/1.1\r\nContent-Length: 100\r\n\r\n"), CorHttpTooLarge);
  COR_CHECK_INT(parse("POST /a HTTP/1.1\r\nContent-Length: 101\r\n\r\n"), CorHttpOk);
  COR_CHECK(connP->bodyRefused);
  COR_CHECK(connP->keepAlive == false);
  COR_CHECK_STR(connP->path.s, "/a");
  COR_CHECK_INT(connP->contentLength, 101);

  COR_CHECK_INT(parse("POST /a HTTP/1.1\r\nConnection: keep-alive\r\nContent-Length: 101\r\nConnection: keep-alive\r\n\r\nabc"), CorHttpOk);
  COR_CHECK(connP->bodyRefused);
  COR_CHECK(connP->keepAlive == false);
  COR_CHECK(connP->body.s == NULL);
}


COR_TEST(connectionHeader)
{
  struct { const char* version; const char* headers; bool keepAlive; } v[] =
  {
    { "1.1", "",                                                        true  },
    { "1.1", "Connection: close\r\n",                                   false },
    { "1.1", "connection:CLOSE\r\n",                                    false },
    { "1.1", "Connection: keep-alive\r\n",                              true  },
    { "1.1", "Connection: Upgrade, close\r\n",                          false },
    { "1.1", "Connection: ,, TE\t,\tclose \r\n",                        false },
    { "1.1", "Connection: close, keep-alive\r\n",                       false },
    { "1.1", "Connection: close\r\nConnection: keep-alive\r\n",         false },
    { "1.1", "Connection: closed\r\n",                                  true  },
    { "1.1", "Connection: not-close\r\n",                               true  },
    { "1.1", "Connection: Upgrade\r\n",                                 true  },
    { "1.1", "Connection:\r\n",                                         true  },
    { "1.0", "",                                                        false },
    { "1.0", "Connection: Keep-Alive\r\n",                              true  },
    { "1.0", "Connection: TE, keep-alive\r\n",                          true  },
    { "1.0", "Connection: keep-alive, close\r\n",                       false },
    { "1.0", "Connection: close\r\n",                                   false }
  };

  for (unsigned int ix = 0; ix < sizeof(v) / sizeof(v[0]); ix++)
  {
    char request[256];

    snprintf(request, sizeof(request), "GET / HTTP/%s\r\n%s\r\n", v[ix].version, v[ix].headers);
    COR_CHECK_INT(parse(request), CorHttpOk);
    if (COR_CHECK_INT(connP->keepAlive, v[ix].keepAlive) == false)
      COR_CHECK_STR(v[ix].headers, v[ix].version);
  }
}


COR_TEST(twoHosts)
{
  COR_CHECK_INT(parse("GET / HTTP/1.1\r\nHost: a\r\nHost: b\r\n\r\n"), CorHttpParseError);
}


COR_TEST(headerLimit)
{
  char request[8192];
  int  len = snprintf(request, sizeof(request), "GET / HTTP/1.1\r\n");

  for (int ix = 0; ix < COR_HTTP_MAX_HEADERS; ix++)
    len += snprintf(&request[len], sizeof(request) - len, "H%d: %d\r\n", ix, ix);
  snprintf(&request[len], sizeof(request) - len, "\r\n");
  COR_CHECK_INT(parse(request), CorHttpOk);
  COR_CHECK_INT(connP->headers, COR_HTTP_MAX_HEADERS);
  COR_CHECK(connP->headersTruncated == false);
  COR_CHECK_STR(corHttpHeader(connP, "h63"), "63");

  snprintf(&request[len], sizeof(request) - len, "One-More: 1\r\n\r\n");
  COR_CHECK_INT(parse(request), CorHttpOk);
  COR_CHECK_INT(connP->headers, COR_HTTP_MAX_HEADERS);
  COR_CHECK(connP->headersTruncated);

  snprintf(&request[len], sizeof(request) - len, "Content-Length: 3\r\n\r\nabc");   // the body is found all the same
  COR_CHECK_INT(parse(request), CorHttpOk);
  COR_CHECK(connP->headersTruncated);
  COR_CHECK_STR(connP->body.s, "abc");
  COR_CHECK_INT(connP->requestEnd, connP->bufUsed);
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


COR_TEST(expectContinue)
{
  COR_CHECK_INT(parse("POST / HTTP/1.1\r\nContent-Length: 3\r\nExpect: 100-Continue\r\n\r\n"), CorHttpAgain);
  COR_CHECK(connP->expectContinue);
  COR_CHECK_INT(parse("POST / HTTP/1.1\r\nEXPECT:100-continue\r\nTransfer-Encoding: chunked\r\n\r\n"), CorHttpAgain);
  COR_CHECK(connP->expectContinue);
  COR_CHECK_INT(parse("POST / HTTP/1.1\r\nContent-Length: 3\r\nExpect: 100-continue\r\n\r\nabc"), CorHttpOk);    // the body is here already
  COR_CHECK(connP->expectContinue == false);
  COR_CHECK_INT(parse("POST / HTTP/1.1\r\nContent-Length: 3\r\nExpect: 200\r\nExpected: 100-continue\r\n\r\n"), CorHttpAgain);
  COR_CHECK(connP->expectContinue == false);
  COR_CHECK_INT(parse("POST / HTTP/1.1\r\nContent-Length: 3\r\n\r\n"), CorHttpAgain);
  COR_CHECK(connP->expectContinue == false);
}


#define CHUNKED "POST /c HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked\r\n\r\n"

COR_TEST(chunkedBody)
{
  struct { const char* chunks; const char* body; } v[] =
  {
    { "0\r\n\r\n",                                                    NULL           },
    { "3\r\nabc\r\n0\r\n\r\n",                                        "abc"          },
    { "3\r\nabc\r\n1\r\n-\r\n2\r\nde\r\n0\r\n\r\n",                   "abc-de"       },
    { "0003\r\nabc\r\n0000\r\n\r\n",                                  "abc"          },
    { "a\r\n0123456789\r\nA\r\nabcdefghij\r\n0\r\n\r\n",              "0123456789abcdefghij" },
    { "3;name=value\r\nabc\r\n0;last\r\n\r\n",                        "abc"          },
    { "3 ;name=\"v\"\r\nabc\r\n0 \r\n\r\n",                           "abc"          },
    { "3\r\nabc\r\n0\r\nTrailer: 1\r\nOther: 2\r\n\r\n",              "abc"          },
    { "8\r\n\r\n0\r\n\r\n\r\r\n0\r\n\r\n",                            "\r\n0\r\n\r\n\r" }
  };

  for (unsigned int ix = 0; ix < sizeof(v) / sizeof(v[0]); ix++)
  {
    char request[256];

    snprintf(request, sizeof(request), "%s%s", CHUNKED, v[ix].chunks);
    COR_CHECK_INT(parse(request), CorHttpOk);
    COR_CHECK_STR(connP->body.s, v[ix].body);
    COR_CHECK_INT(connP->body.len, (v[ix].body == NULL) ? 0 : strlen(v[ix].body));
    COR_CHECK_INT(connP->contentLength, -1);
    COR_CHECK_INT(connP->requestEnd, connP->bufUsed);
    COR_CHECK_STR(connP->path.s, "/c");
    COR_CHECK_INT(connP->headers, 2);                                 // no trailers among them
    slicesCheck();

    int len = strlen(request);
    snprintf(&request[len], sizeof(request) - len, "GET / HTTP/1.1\r\n\r\n");
    COR_CHECK_INT(parse(request), CorHttpOk);
    COR_CHECK_INT(connP->requestEnd, len);
    COR_CHECK_INT(connP->buf[len], 'G');
  }
}


COR_TEST(chunkedRefused)
{
  const char* badV[] = { "\r\n", "g\r\n", "+3\r\nabc\r\n0\r\n\r\n", "-1\r\n", "0x3\r\nabc\r\n0\r\n\r\n", " 3\r\nabc\r\n0\r\n\r\n", "3 3\r\nabc\r\n0\r\n\r\n",
                         "3x\r\nabc\r\n0\r\n\r\n", "3\nabc\r\n0\r\n\r\n", "3;a\nabc\r\n0\r\n\r\n", "3;\ra\r\nabc\r\n0\r\n\r\n", "3\r\nabcd\r\n0\r\n\r\n", "3\r\nabc0\r\n\r\n",
                         "3\r\nabc\n\n0\r\n\r\n", "3\r\nabc\r\r0\r\n\r\n", ";a\r\n", "0\r\nTrailer: 1\n\r\n", "0\r\n\n", "0\n\r\n", "0\r\nTrai\rler: 1\r\n\r\n" };

  for (unsigned int ix = 0; ix < sizeof(badV) / sizeof(badV[0]); ix++)
  {
    char request[256];

    snprintf(request, sizeof(request), "%s%s", CHUNKED, badV[ix]);
    if (COR_CHECK_INT(parse(request), CorHttpParseError) == false)
      COR_CHECK_STR(badV[ix], "refused");
  }
}


COR_TEST(chunkSizeOverflow)
{
  const char* hugeV[] = { "7fffffff", "80000000", "ffffffff", "100000003", "ffffffffffffffff", "10000000000000003", "fffffffffffffffffffffffffffff" };

  for (unsigned int ix = 0; ix < sizeof(hugeV) / sizeof(hugeV[0]); ix++)
  {
    char request[256];

    snprintf(request, sizeof(request), "%s%s\r\nabc\r\n0\r\n\r\n", CHUNKED, hugeV[ix]);
    COR_CHECK_INT(parse(request), CorHttpTooLarge);
  }

  server.maxRequestSize = 1000;                                       // a chunk over the cap is refused when it is announced
  COR_CHECK_INT(parse(CHUNKED "3e8\r\nabc"), CorHttpTooLarge);
  COR_CHECK_INT(parse(CHUNKED "300\r\nabc"), CorHttpAgain);
}


COR_TEST(chunkLineLimit)
{
  char request[10000];
  int  len = snprintf(request, sizeof(request), "%s3;", CHUNKED);

  memset(&request[len], 'x', 9000);
  COR_CHECK_INT(parseN(request, len + 100),  CorHttpAgain);
  COR_CHECK_INT(parseN(request, len + 9000), CorHttpParseError);      // a line without an end

  len = snprintf(request, sizeof(request), "%s0\r\nT: ", CHUNKED);
  memset(&request[len], 'x', 9000);
  COR_CHECK_INT(parseN(request, len + 100),  CorHttpAgain);
  COR_CHECK_INT(parseN(request, len + 9000), CorHttpParseError);

  len = snprintf(request, sizeof(request), "%s0\r\n", CHUNKED);       // many trailers
  for (int ix = 0; ix < 900; ix++)
    len += snprintf(&request[len], sizeof(request) - len, "Trail: 1\r\n");
  COR_CHECK_INT(parseN(request, 5000), CorHttpAgain);
  COR_CHECK_INT(parseN(request, len),  CorHttpParseError);
}


//
// RFC 9112 6.1 and 6.3: a request whose end two recipients can see in two places is refused
//
COR_TEST(transferEncodingRefused)
{
  const char* badV[] =
  {
    "HTTP/1.1\r\nTransfer-Encoding: chunked\r\nContent-Length: 5",
    "HTTP/1.1\r\nContent-Length: 5\r\nTransfer-Encoding: chunked",
    "HTTP/1.1\r\nContent-Length: 0\r\ntransfer-encoding:chunked",
    "HTTP/1.1\r\nTransfer-Encoding: gzip, chunked",
    "HTTP/1.1\r\nTransfer-Encoding: chunked, identity",
    "HTTP/1.1\r\nTransfer-Encoding: identity",
    "HTTP/1.1\r\nTransfer-Encoding: xchunked",
    "HTTP/1.1\r\nTransfer-Encoding: chunkedx",
    "HTTP/1.1\r\nTransfer-Encoding: \"chunked\"",
    "HTTP/1.1\r\nTransfer-Encoding:",
    "HTTP/1.1\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding: chunked",
    "HTTP/1.1\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding: identity",
    "HTTP/1.1\r\nTransfer-Encoding : chunked",
    "HTTP/1.1\r\nTransfer-Encoding:\x0b" "chunked",
    "HTTP/1.1\r\n Transfer-Encoding: chunked",
    "HTTP/1.1\r\nX: a\r\n Transfer-Encoding: chunked",
    "HTTP/1.0\r\nTransfer-Encoding: chunked",
    "HTTP/1.0\r\nConnection: keep-alive\r\nTransfer-Encoding: chunked"
  };

  for (unsigned int ix = 0; ix < sizeof(badV) / sizeof(badV[0]); ix++)
  {
    char request[256];

    snprintf(request, sizeof(request), "POST / %s\r\n\r\n5\r\nabcde\r\n0\r\n\r\n", badV[ix]);
    if (COR_CHECK_INT(parse(request), CorHttpParseError) == false)
      COR_CHECK_STR(badV[ix], "refused");
  }

  COR_CHECK_INT(parse("POST / HTTP/1.1\r\nTRANSFER-ENCODING: \tChunked \r\n\r\n0\r\n\r\n"), CorHttpOk);
}


static const char* sampleV[] =
{
  "GET /v1/buildings?type=Office&limit=5 HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n",
  "POST /v1 HTTP/1.1\r\nHost: h\r\nContent-Length: 12\r\nExpect: 100-continue\r\n\r\n{\"a\":\r\n\r\n12}",
  "POST /v1 HTTP/1.1\nHost: h\nContent-Length: 3\n\nabc",
  "POST /v1 HTTP/1.1\r\nTransfer-Encoding: chunked\r\nExpect: 100-continue\r\n\r\n4;x=y\r\n\r\n\r\n\r\n10\r\n0123456789abcdef\r\n0\r\nT: 1\r\n\r\n"
};


//
// A request cut at every byte is incomplete, and arriving one byte at a time it is the same request as all at once
//
COR_TEST(everyCutAndByteByByte)
{
  for (unsigned int ix = 0; ix < sizeof(sampleV) / sizeof(sampleV[0]); ix++)
  {
    const char* request = sampleV[ix];
    int         len     = strlen(request);
    char        whole[1024];

    COR_CHECK_INT(parse(request), CorHttpOk);
    snprintf(whole, sizeof(whole), "%s", parsed());

    for (int cut = 0; cut < len; cut++)
      COR_CHECK_INT(parseN(request, cut), CorHttpAgain);

    for (int step = 1; step < 40; step++)
    {
      int at = 0;

      connGive();
      while (at < len)
      {
        int next = (at + step < len) ? at + step : len;

        received(request, at, next);
        at = next;
        COR_CHECK_INT(corHttpParse(connP), (at < len) ? CorHttpAgain : CorHttpOk);
      }

      COR_CHECK_STR(parsed(), whole);
      COR_CHECK_INT(connP->requestEnd, len);
      slicesCheck();
    }
  }
}


//
// Every byte replaced by every value, and every byte removed: an answer, and nothing read or written outside of the buffer
//
COR_TEST(everyByteReplaced)
{
  for (unsigned int ix = 0; ix < sizeof(sampleV) / sizeof(sampleV[0]); ix++)
  {
    int  len = strlen(sampleV[ix]);
    char request[256];

    for (int at = 0; at < len; at++)
    {
      for (int value = 0; value <= 256; value++)
      {
        CorHttpStatus s;

        memcpy(request, sampleV[ix], len);
        if (value < 256)
        {
          request[at] = (char) value;
          s           = parseN(request, len);
        }
        else
        {
          memmove(&request[at], &request[at + 1], len - at - 1);
          s = parseN(request, len - 1);
        }

        COR_CHECK((s == CorHttpOk) || (s == CorHttpAgain) || (s == CorHttpParseError) || (s == CorHttpTooLarge));
        if (s == CorHttpOk)
          slicesCheck();
      }
    }
  }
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
