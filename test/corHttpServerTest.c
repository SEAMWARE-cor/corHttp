//
// FILE            corHttpServerTest.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// A server on a port of 127.0.0.1 that the kernel picks, its loop on a thread of its own, and clients of plain sockets.
//
#include <arpa/inet.h>                  // inet_ntop, htons, ntohs
#include <errno.h>                      // errno
#include <fcntl.h>                      // open, fcntl
#include <netinet/in.h>                 // sockaddr_in, sockaddr_in6
#include <poll.h>                       // POLLIN
#include <pthread.h>                    // pthread_*
#include <stdatomic.h>                  // atomic_int
#include <stdio.h>                      // snprintf
#include <stdlib.h>                     // malloc, free, strtol, mkdtemp
#include <string.h>                     // strcmp, strstr, memcmp, memset
#include <sys/socket.h>                 // socket, connect, recv, shutdown
#include <sys/time.h>                   // timeval
#include <unistd.h>                     // write, close, unlink, rmdir, usleep

#include "corBase/corUnitTest.h"        // COR_TEST, COR_CHECK*
#include "corBase/corMemory.h"          // corMemoryWaiting
#include "corBase/corCo.h"              // corCoCreate
#include "corBase/corCoLoop.h"          // corCoLoopInit, corCoLoopWait, corCoLoopResume
#include "corBase/corLinux.h"           // corEventfdSignal, epoll_event
#include "corHttp/CorHttp.h"
#include "corHttp/corHttpInternal.h"    // COR_HTTP_CONN_IDLE

#include "mocks.h"


// -----------------------------------------------------------------------------
//
// The server
//
static CorHttpServer         server;
static pthread_t             loop;
static atomic_bool           loopRuns;
static atomic_int            requests;           // that reached the callback
static atomic_int            dones;              // that were reported over
static CorHttpConn* volatile kept;               // a connection that a test's handler suspended or held
static void                (*handler)(CorHttpConn* connP);
static void                (*doneHandler)(CorHttpConn* connP);

static CorHttpListenOptions  loopback = { "127.0.0.1", false, false };


static void msleep(int ms)
{
  usleep(ms * 1000);
}

//
// until - wait for something to become true, 5 seconds at most
//
#define until(condition)  for (int ms = 0; (ms < 5000) && ((condition) == false); ms++) { msleep(1); }


//
// echo - the request in the body of its answer
//
static void echo(CorHttpConn* connP)
{
  int   size = 100 + connP->method.len + connP->path.len + connP->query.len + connP->body.len;
  char* out  = (char*) malloc(size);
  int   len  = snprintf(out, size, "%s %s%s%s [%s]", connP->method.s, connP->path.s, (connP->query.s != NULL) ? "?" : "", (connP->query.s != NULL) ? connP->query.s : "",
                        (connP->body.s != NULL) ? connP->body.s : "");

  connP->userData = out;                         // freed when the response is out: requestOver
  corHttpResponseStatus(connP, 200);
  corHttpResponseBody(connP, out, len);
}

static void requestIn(CorHttpConn* connP)
{
  atomic_fetch_add(&requests, 1);
  connP->userData = NULL;
  ((handler != NULL) ? handler : echo)(connP);
}

static void requestOver(CorHttpConn* connP)
{
  atomic_fetch_add(&dones, 1);
  if (doneHandler != NULL)
    doneHandler(connP);
  free(connP->userData);
  connP->userData = NULL;
}

static void* loopThread(void* vP)
{
  CorHttpServer* serverP = (CorHttpServer*) vP;

  corCoLoopInit(serverP->epollFd);
  atomic_store(&loopRuns, true);
  COR_CHECK_INT(corHttpServe(serverP), CorHttpOk);
  corHttpServeEnd(serverP);
  atomic_store(&loopRuns, false);
  return NULL;
}

static void serverInit(int connections)
{
  COR_CHECK_INT(corHttpInitOptions(&server, 0, &loopback, connections, requestIn), CorHttpOk);
  server.doneCb = requestOver;
}

static void serverRun(void)
{
  pthread_create(&loop, NULL, loopThread, &server);
}

static void serverStart(void)
{
  serverInit(8);
  serverRun();
}

static void serverStop(void)
{
  corHttpStop(&server);
  pthread_join(loop, NULL);
  corHttpRelease(&server);
}


// -----------------------------------------------------------------------------
//
// A client
//
static unsigned short portOf(int listenFd)
{
  struct sockaddr_in addr;
  socklen_t          len = sizeof(addr);

  getsockname(listenFd, (struct sockaddr*) &addr, &len);
  return ntohs(addr.sin_port);
}

static int client(void)
{
  struct sockaddr_in addr;
  struct timeval     tv = { 5, 0 };
  int                fd = socket(AF_INET, SOCK_STREAM, 0);

  memset(&addr, 0, sizeof(addr));
  addr.sin_family      = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port        = htons(portOf(server.listenFd));
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  COR_CHECK_INT(connect(fd, (struct sockaddr*) &addr, sizeof(addr)), 0);
  return fd;
}

static void say(int fd, const char* text)
{
  COR_CHECK_INT(write(fd, text, strlen(text)), strlen(text));
}


//
// lineIn - a line, without its CRLF; "" also at the end
//
static char* lineIn(int fd)
{
  static char line[1000];
  int         len = 0;

  while ((len < (int) sizeof(line) - 1) && (recv(fd, &line[len], 1, 0) == 1) && (line[len] != '\n'))
    len++;
  if ((len > 0) && (line[len - 1] == '\r'))
    len--;
  line[len] = 0;
  return line;
}

static int bytesIn(int fd, char* buf, int len)
{
  int     got = 0;
  ssize_t n;

  while ((got < len) && ((n = recv(fd, &buf[got], len - got, 0)) > 0))
    got += n;
  return got;
}


//
// answerIn - a response: its head, but the Date, one line behind the other with a '|' between them; the body to bodyP
//
static const char* answerIn(int fd, char** bodyP, int* bodyLenP)
{
  static char head[2000];
  int         len     = 0;
  int         length  = -1;
  bool        chunked = false;
  char*       line;

  head[0]   = 0;
  *bodyLenP = 0;
  *bodyP    = (char*) calloc(1, 1);

  while (*(line = lineIn(fd)) != 0)
  {
    if (strncmp(line, "Date: ", 6) == 0)
      continue;
    if (strncmp(line, "Content-Length: ", 16) == 0)
      length = strtol(&line[16], NULL, 10);
    if (strcmp(line, "Transfer-Encoding: chunked") == 0)
      chunked = true;
    len += snprintf(&head[len], sizeof(head) - len, "%s%s", (len == 0) ? "" : "|", line);
  }

  if (length > 0)
  {
    *bodyP       = (char*) realloc(*bodyP, length + 1);
    *bodyLenP    = bytesIn(fd, *bodyP, length);
    (*bodyP)[*bodyLenP] = 0;
  }

  while (chunked == true)
  {
    int size = strtol(lineIn(fd), NULL, 16);

    *bodyP     = (char*) realloc(*bodyP, *bodyLenP + size + 1);
    *bodyLenP += bytesIn(fd, &(*bodyP)[*bodyLenP], size);
    (*bodyP)[*bodyLenP] = 0;
    COR_CHECK_STR(lineIn(fd), "");
    if (size == 0)
      break;
  }

  return head;
}


//
// answer - a response with a short body: "<head>|<body>"
//
static const char* answer(int fd)
{
  static char out[4000];
  char*       body;
  int         bodyLen;
  const char* head = answerIn(fd, &body, &bodyLen);

  snprintf(out, sizeof(out), "%s|%s", head, body);
  free(body);
  return out;
}

static const char* ask(int fd, const char* text)
{
  say(fd, text);
  return answer(fd);
}

#define OK(length, body)     "HTTP/1.1 200 OK|Content-Length: " length "|" body
#define CLOSED(length, body) "HTTP/1.1 200 OK|Connection: close|Content-Length: " length "|" body


//
// ended - the server closed the connection, and sent nothing more before
//
static bool ended(int fd)
{
  char    c;
  ssize_t n     = recv(fd, &c, 1, 0);
  bool    isEnd = (n == 0) || ((n < 0) && (errno == ECONNRESET));

  close(fd);
  return isEnd;
}

#if defined(__linux__)    // mocks
static bool isOpen(int fd)
{
  return fcntl(fd, F_GETFD, 0) != -1;
}
#endif  // mocks


// -----------------------------------------------------------------------------
//
// Listening
//
static unsigned short addressOf(CorHttpServer* serverP, char* address, int size)
{
  struct sockaddr_storage addr;
  socklen_t               len = sizeof(addr);

  getsockname(serverP->listenFd, (struct sockaddr*) &addr, &len);

  if (addr.ss_family == AF_INET6)
    inet_ntop(AF_INET6, &((struct sockaddr_in6*) &addr)->sin6_addr, address, size);
  else
    inet_ntop(AF_INET, &((struct sockaddr_in*) &addr)->sin_addr, address, size);

  return ntohs(((struct sockaddr_in*) &addr)->sin_port);              // at the same place in both
}


COR_TEST(portInUse)
{
  CorHttpServer second;
  char          address[64];

  COR_CHECK_INT(corHttpInit(&server, 0, 4, echo), CorHttpOk);
  unsigned short port = addressOf(&server, address, sizeof(address));
  COR_CHECK_STR(address, "0.0.0.0");

  errno = 0;
  COR_CHECK_INT(corHttpInit(&second, port, 4, echo), CorHttpError);
  COR_CHECK_INT(errno, EADDRINUSE);
  corHttpRelease(&second);                                            // a server that did not start: nothing to give back

  CorHttpListenOptions reuse = { "", true, false };                   // both have to ask for it
  COR_CHECK_INT(corHttpInitOptions(&second, port, &reuse, 4, echo), CorHttpError);
  corHttpRelease(&server);

  COR_CHECK_INT(corHttpInitOptions(&server, 0, &reuse, 0, echo), CorHttpOk);
  COR_CHECK_INT(server.connPoolSize, COR_HTTP_CONN_POOL_SIZE);        // 0: the default
  port = addressOf(&server, address, sizeof(address));
  COR_CHECK_INT(corHttpInitOptions(&second, port, &reuse, 4, echo), CorHttpOk);
  corHttpRelease(&second);
  corHttpRelease(&server);
}


COR_TEST(bindAddress)
{
  char address[64];

  COR_CHECK_INT(corHttpInitOptions(&server, 0, &loopback, 4, echo), CorHttpOk);
  addressOf(&server, address, sizeof(address));
  COR_CHECK_STR(address, "127.0.0.1");
  corHttpRelease(&server);

  CorHttpListenOptions ipv6 = { "::1", false, false };
  if (corHttpInitOptions(&server, 0, &ipv6, 4, echo) == CorHttpOk)    // a machine without IPv6 has none
  {
    addressOf(&server, address, sizeof(address));
    COR_CHECK_STR(address, "::1");
    corHttpRelease(&server);
  }
  else
    COR_CHECK((errno == EADDRNOTAVAIL) || (errno == EAFNOSUPPORT));

  CorHttpListenOptions name = { "localhost", false, false };          // not a host name
  errno = 0;
  COR_CHECK_INT(corHttpInitOptions(&server, 0, &name, 4, echo), CorHttpError);
  COR_CHECK_INT(errno, EINVAL);

  COR_CHECK_INT(corHttpInit(&server, 0, 4, NULL), CorHttpError);      // no callback
  corHttpServeEnd(&server);
}


// -----------------------------------------------------------------------------
//
// Requests and responses
//
COR_TEST(keepAlive)
{
  serverStart();
  int fd = client();

  COR_CHECK_STR(ask(fd, "GET /a?b=c HTTP/1.1\r\nHost: h\r\n\r\n"), OK("13", "GET /a?b=c []"));
  COR_CHECK_STR(ask(fd, "POST /a HTTP/1.1\r\nContent-Length: 3\r\n\r\nabc"), OK("13", "POST /a [abc]"));
  COR_CHECK_STR(ask(fd, "GET /a HTTP/1.0\r\nConnection: keep-alive\r\n\r\n"), OK("9", "GET /a []"));
  COR_CHECK_STR(ask(fd, "GET /b HTTP/1.1\r\nConnection: close\r\n\r\n"), CLOSED("9", "GET /b []"));
  COR_CHECK(ended(fd));

  fd = client();
  COR_CHECK_STR(ask(fd, "GET /a HTTP/1.0\r\n\r\n"), CLOSED("9", "GET /a []"));
  COR_CHECK(ended(fd));

  serverStop();
  COR_CHECK_INT(requests, 5);
  COR_CHECK_INT(dones, 5);
}


COR_TEST(chunkedRequest)
{
  const char* text = "POST /a HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nab\r\n1\r\nc\r\n0\r\n\r\n";

  serverStart();
  int fd = client();
  COR_CHECK_STR(ask(fd, text), OK("13", "POST /a [abc]"));
  COR_CHECK_STR(ask(fd, text), OK("13", "POST /a [abc]"));
  close(fd);
  serverStop();
}


COR_TEST(oneByteAtATime)
{
  const char* text = "POST /slow HTTP/1.1\r\nHost: h\r\nContent-Length: 5\r\n\r\nabcde";

  serverStart();
  int fd = client();
  for (const char* p = text; *p != 0; p++)
  {
    COR_CHECK_INT(write(fd, p, 1), 1);
    usleep(500);
  }
  COR_CHECK_STR(answer(fd), OK("18", "POST /slow [abcde]"));
  close(fd);
  serverStop();
}


COR_TEST(largeRequest)
{
  int   size = 3000000;
  char* text = (char*) malloc(size + 100);
  char* body;
  int   len;

  serverStart();
  int fd    = client();
  int start = snprintf(text, 100, "POST / HTTP/1.1\r\nContent-Length: %d\r\n\r\n", size);

  for (int ix = 0; ix < size; ix++)
    text[start + ix] = 'a' + ix % 23;
  text[start + size] = 0;
  say(fd, text);
  answerIn(fd, &body, &len);
  COR_CHECK_INT(len, size + 9);
  COR_CHECK((len == size + 9) && (memcmp(&body[8], &text[start], size) == 0));
  free(body);
  free(text);
  close(fd);
  serverStop();
}


COR_TEST(refusedByTheServer)
{
  char text[5000];
  int  len = snprintf(text, sizeof(text), "GET / HTTP/1.1\r\n");

  serverStart();

  int fd = client();
  COR_CHECK_STR(ask(fd, "GET / HTTP/1.1\r\nno colon\r\n\r\n"), "HTTP/1.1 400 Bad Request|Connection: close|Content-Length: 0|");
  COR_CHECK(ended(fd));

  for (int ix = 0; ix < 65; ix++)
    len += snprintf(&text[len], sizeof(text) - len, "H%d: v\r\n", ix);
  snprintf(&text[len], sizeof(text) - len, "\r\n");
  fd = client();
  COR_CHECK_STR(ask(fd, text), "HTTP/1.1 431 Request Header Fields Too Large|Connection: close|Content-Length: 0|");
  COR_CHECK(ended(fd));

  serverStop();
  COR_CHECK_INT(requests, 0);
  COR_CHECK_INT(dones, 0);
}


//
// The cap is the size of the largest request that is served
//
static void lengthSay(CorHttpConn* connP)
{
  if (connP->bodyRefused == true)
  {
    corHttpResponseStatus(connP, 413);
    corHttpResponseHeader(connP, "Refused", corHttpHeader(connP, "Content-Length"));
    return;
  }

  char* out = (char*) malloc(20);
  connP->userData = out;
  corHttpResponseStatus(connP, 200);
  corHttpResponseBody(connP, out, snprintf(out, 20, "%d", connP->body.len));
}

COR_TEST(requestCap)
{
  static char text[21000];
  int         start = snprintf(text, sizeof(text), "POST / HTTP/1.1\r\nContent-Length: 19000\r\n\r\n");

  handler = lengthSay;
  serverInit(4);
  server.maxRequestSize = 19000 + start;
  serverRun();

  memset(&text[start], 'x', 19000);
  int fd = client();
  COR_CHECK_STR(ask(fd, text), OK("5", "19000"));                     // exactly the cap
  COR_CHECK_STR(ask(fd, text), OK("5", "19000"));
  close(fd);

  fd = client();
  COR_CHECK_STR(ask(fd, "POST / HTTP/1.1\r\nContent-Length: 19001\r\n\r\n"), "HTTP/1.1 413 Content Too Large|Connection: close|Content-Length: 0|");
  COR_CHECK(ended(fd));

  fd = client();
  COR_CHECK_STR(ask(fd, "POST / HTTP/1.1\r\nContent-Length: 99999999999999999999\r\n\r\n"),
                "HTTP/1.1 413 Content Too Large|Connection: close|Refused: 99999999999999999999|Content-Length: 0|");
  COR_CHECK(ended(fd));

  memset(text, 'x', 20000);                                           // no end of the header section
  text[20000] = 0;
  fd = client();
  COR_CHECK_STR(ask(fd, text), "HTTP/1.1 413 Content Too Large|Connection: close|Content-Length: 0|");
  COR_CHECK(ended(fd));

  serverStop();
}


//
// The body is announced, and does not fit once it is here: the answer must not look at the request, that the growing
// buffer has moved
//
COR_TEST(tooLargeWithARequestRead)
{
  static char text[41000];

  serverInit(4);
  server.maxRequestSize = 30000;
  serverRun();

  int fd = client();
  say(fd, "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n");
  msleep(50);
  memset(text, 'x', 40000);
  say(fd, "6000\r\n");
  say(fd, text);
  const char* head = answer(fd);
  COR_CHECK((strncmp(head, "HTTP/1.1 413 ", 13) == 0) || (strncmp(head, "HTTP/1.1 400 ", 13) == 0));
  close(fd);
  serverStop();
}


//
// Two lengths: refused at once - and what comes behind changes nothing
//
COR_TEST(twoLengthsAndMuchMore)
{
  static char text[150001];

  serverInit(4);
  server.maxRequestSize = 100000;
  serverRun();

  int fd = client();
  say(fd, "POST / HTTP/1.1\r\nContent-Length: 1\r\nContent-Length: 90000\r\n\r\nx");
  COR_CHECK_STR(answer(fd), "HTTP/1.1 400 Bad Request|Connection: close|Content-Length: 0|");
  memset(text, 'x', 150000);
  send(fd, text, 150000, MSG_NOSIGNAL);                               // the server may have closed already
  close(fd);

  COR_CHECK_STR(ask(client(), "GET /a HTTP/1.1\r\nConnection: close\r\n\r\n"), CLOSED("9", "GET /a []"));
  serverStop();
  COR_CHECK_INT(requests, 1);
}


COR_TEST(expectContinue)
{
  serverStart();
  int fd = client();

  say(fd, "POST /a HTTP/1.1\r\nContent-Length: 6\r\nExpect: 100-continue\r\n\r\n");
  COR_CHECK_STR(lineIn(fd), "HTTP/1.1 100 Continue");
  COR_CHECK_STR(lineIn(fd), "");
  say(fd, "abc");
  msleep(20);                                                         // told once
  COR_CHECK_STR(ask(fd, "def"), OK("16", "POST /a [abcdef]"));
  close(fd);
  serverStop();
}


COR_TEST(expectContinueChunked)
{
  serverStart();
  int fd = client();

  say(fd, "POST /b HTTP/1.1\r\nTransfer-Encoding: chunked\r\nExpect: 100-continue\r\n\r\n");
  COR_CHECK_STR(lineIn(fd), "HTTP/1.1 100 Continue");
  COR_CHECK_STR(lineIn(fd), "");
  COR_CHECK_STR(ask(fd, "1\r\na\r\n0\r\n\r\n"), OK("11", "POST /b [a]"));

  close(fd);
  serverStop();
}


//
// More than one request in one piece: the first is answered, and the client told that the others are not - it sends
// them again on a new connection (RFC 9112 9.3.2) instead of waiting for answers that do not come
//
COR_TEST(requestsBehindARequest)
{
  serverStart();

  int fd = client();
  COR_CHECK_STR(ask(fd, "GET /1 HTTP/1.1\r\n\r\nGET /2 HTTP/1.1\r\n\r\n"), CLOSED("9", "GET /1 []"));
  COR_CHECK(ended(fd));

  fd = client();
  COR_CHECK_STR(ask(fd, "POST /1 HTTP/1.1\r\nContent-Length: 1\r\n\r\naGET /2 HTTP/1.1\r\n\r\n"), CLOSED("11", "POST /1 [a]"));
  COR_CHECK(ended(fd));

  fd = client();                                                      // an empty line behind a body is not a request
  COR_CHECK_STR(ask(fd, "POST /1 HTTP/1.1\r\nContent-Length: 1\r\n\r\na\r\n"), OK("11", "POST /1 [a]"));
  COR_CHECK_STR(ask(fd, "\r\nGET /2 HTTP/1.1\r\n\r\n"), OK("9", "GET /2 []"));
  close(fd);

  serverStop();
}


#define BIG  20000000                                                 // more than a socket takes

static void bigAnswer(CorHttpConn* connP)
{
  if (strcmp(connP->path.s, "/big") != 0)
  {
    echo(connP);
    return;
  }

  char* out = (char*) malloc(BIG);

  for (int ix = 0; ix < BIG; ix++)
    out[ix] = 'a' + ix % 23;
  connP->userData = out;
  corHttpResponseStatus(connP, 200);
  corHttpResponseHeader(connP, "Path", connP->path.s);
  corHttpResponseBody(connP, out, BIG);
}

static bool bigIn(int fd)
{
  char* body;
  int   len;

  answerIn(fd, &body, &len);

  bool ok = (len == BIG);
  for (int ix = 0; (ix < BIG) && (ok == true); ix++)
    ok = (body[ix] == 'a' + ix % 23);
  free(body);
  return ok;
}

//
// A request that comes while the answer to the one before it is still being written waits for its turn
//
COR_TEST(requestBehindALargeAnswer)
{
  handler = bigAnswer;
  serverStart();

  int fd = client();
  say(fd, "GET /big HTTP/1.1\r\n\r\n");
  until(requests == 1);
  msleep(100);                                                        // the socket is full by now
  say(fd, "GET /next HTTP/1.1\r\n\r\n");
  msleep(100);
  COR_CHECK_INT(requests, 1);
  COR_CHECK(bigIn(fd));
  COR_CHECK_STR(answer(fd), OK("12", "GET /next []"));
  close(fd);

  fd = client();                                                      // a client that leaves in the middle
  say(fd, "GET /big HTTP/1.1\r\n\r\n");
  until(requests == 3);
  msleep(50);
  close(fd);
  until(dones == 3);
  COR_CHECK_INT(dones, 3);
  serverStop();
}


COR_TEST(noKeepAlive)
{
  handler = bigAnswer;
  serverInit(4);
  server.keepAliveTimeout = 0;
  serverRun();

  int fd = client();
  COR_CHECK_STR(ask(fd, "GET /a HTTP/1.1\r\n\r\n"), CLOSED("9", "GET /a []"));
  COR_CHECK(ended(fd));

  fd = client();                                                      // and after an answer written in pieces
  say(fd, "GET /big HTTP/1.1\r\n\r\n");
  msleep(50);
  COR_CHECK(bigIn(fd));
  COR_CHECK(ended(fd));

  fd = client();                                                      // no timeout either
  msleep(2100);
  COR_CHECK_STR(ask(fd, "GET /b HTTP/1.1\r\n\r\n"), CLOSED("9", "GET /b []"));
  COR_CHECK(ended(fd));
  serverStop();
}


//
// A client that says it sends no more - shutdown(SHUT_WR) - still waits for its answer. The loop starts after that: it
// sees the request and the end in one go
//
COR_TEST(halfClosed)
{
  int fdV[4];

  serverInit(4);
  for (int ix = 0; ix < 4; ix++)
    fdV[ix] = client();
  say(fdV[0], "GET /a HTTP/1.1\r\n\r\n");
  say(fdV[1], "GET /a HTTP/1.1\r\n");                                 // half a request
  say(fdV[2], "GET /a\x01 HTTP/1.1\r\n\r\n");
  for (int ix = 0; ix < 4; ix++)
    shutdown(fdV[ix], SHUT_WR);
  serverRun();

  COR_CHECK_STR(answer(fdV[0]), CLOSED("9", "GET /a []"));
  COR_CHECK(ended(fdV[0]));
  COR_CHECK(ended(fdV[1]));
  COR_CHECK_STR(answer(fdV[2]), "HTTP/1.1 400 Bad Request|Connection: close|Content-Length: 0|");
  COR_CHECK(ended(fdV[2]));
  COR_CHECK(ended(fdV[3]));
  serverStop();
}


COR_TEST(poolExhausted)
{
  serverInit(1);
  serverRun();

  int one = client();
  COR_CHECK_STR(ask(one, "GET /a HTTP/1.1\r\n\r\n"), OK("9", "GET /a []"));
  COR_CHECK(ended(client()));
  COR_CHECK_STR(ask(one, "GET /b HTTP/1.1\r\n\r\n"), OK("9", "GET /b []"));
  close(one);
  until(server.activeConns == 0);
  one = client();
  COR_CHECK_STR(ask(one, "GET /c HTTP/1.1\r\n\r\n"), OK("9", "GET /c []"));
  close(one);
  serverStop();
}


COR_TEST(idleConnectionsClosed)
{
  serverInit(4);
  server.keepAliveTimeout = 1;
  serverRun();

  int one = client();                                                 // never says anything
  int two = client();
  COR_CHECK_STR(ask(two, "GET /a HTTP/1.1\r\n\r\n"), OK("9", "GET /a []"));
  COR_CHECK(ended(one));
  COR_CHECK(ended(two));
  serverStop();
}


// -----------------------------------------------------------------------------
//
// Requests answered later
//
static void suspend(CorHttpConn* connP)
{
  corHttpSuspend(connP);
  kept = connP;
}

COR_TEST(answeredByAnotherThread)
{
  handler = suspend;
  serverStart();

  int fd = client();
  for (int round = 0; round < 3; round++)
  {
    kept = NULL;
    say(fd, "GET /later HTTP/1.1\r\n\r\n");
    until(kept != NULL);
    echo(kept);
    corHttpResume(kept);
    COR_CHECK_STR(answer(fd), OK("13", "GET /later []"));
  }

  kept = NULL;                                                        // the client does not wait for it
  say(fd, "GET /later HTTP/1.1\r\n\r\n");
  until(kept != NULL);
  close(fd);
  msleep(50);
  COR_CHECK_INT(dones, 3);
  echo(kept);
  corHttpResume(kept);
  until(server.activeConns == 0);
  COR_CHECK_INT(dones, 4);
  serverStop();
}


//
// The loop ends with a request that is still suspended: it is left alone until the server is released
//
COR_TEST(stoppedWithARequestSuspended)
{
  handler = suspend;
  serverStart();

  int fd = client();
  say(fd, "GET /later HTTP/1.1\r\n\r\n");
  until(kept != NULL);
  int idle = client();
  until(server.activeConns == 2);
  corHttpStop(&server);
  pthread_join(loop, NULL);
  COR_CHECK(ended(idle));
  COR_CHECK_INT(server.activeConns, 1);
  COR_CHECK_INT(kept->state, COR_HTTP_CONN_IDLE);
  corHttpRelease(&server);
  COR_CHECK(ended(fd));
}


COR_TEST(stoppedBeforeItRuns)
{
  serverInit(4);
  corHttpStop(&server);
  COR_CHECK_INT(corHttpServe(&server), CorHttpOk);
  corHttpRelease(&server);
}


//
// A coroutine of the loop: /now ends without waiting, inside of the callback; the others wait first - /pipe for a pipe
//
static int waitedFor[2];

static void coroutine(void* vP)
{
  CorHttpConn* connP = (CorHttpConn*) vP;

  if (strcmp(connP->path.s, "/pipe") == 0)
  {
    short events = 0;

    COR_CHECK_INT(corCoLoopWait(waitedFor[0], POLLIN, 5000, &events), 1);
    COR_CHECK(events & POLLIN);
  }
  else if (strcmp(connP->path.s, "/now") != 0)
    corCoLoopWait(-1, 0, 100, NULL);
  bigAnswer(connP);
  corHttpResumeHere(connP);
}

static void coroutineStart(CorHttpConn* connP)
{
  corHttpSuspendHere(connP);
  corCoLoopResume(corCoCreate(coroutine, connP));
}

COR_TEST(answeredByACoroutine)
{
  handler = coroutineStart;
  serverStart();

  int fd = client();
  COR_CHECK_STR(ask(fd, "GET /now HTTP/1.1\r\n\r\n"), OK("11", "GET /now []"));
  COR_CHECK_STR(ask(fd, "GET /a HTTP/1.1\r\n\r\n"), OK("9", "GET /a []"));
  say(fd, "GET /1 HTTP/1.1\r\n\r\n");
  msleep(30);
  say(fd, "GET /2 HTTP/1.1\r\n\r\n");                                 // while /1 waits: seen when its answer is out
  COR_CHECK_STR(answer(fd), OK("9", "GET /1 []"));
  COR_CHECK_STR(answer(fd), OK("9", "GET /2 []"));
  say(fd, "GET /big HTTP/1.1\r\n\r\n");
  COR_CHECK(bigIn(fd));

  COR_CHECK_INT(pipe(waitedFor), 0);
  say(fd, "GET /pipe HTTP/1.1\r\n\r\n");
  until(requests == 6);
  COR_CHECK_INT(write(waitedFor[1], "x", 1), 1);
  COR_CHECK_STR(answer(fd), OK("12", "GET /pipe []"));
  close(waitedFor[0]);
  close(waitedFor[1]);

  say(fd, "GET /3 HTTP/1.1\r\n\r\n");                                 // the client leaves while it waits
  until(requests == 7);
  close(fd);
  until(server.activeConns == 0);
  COR_CHECK_INT(server.activeConns, 0);
  COR_CHECK_INT(dones, 7);
  serverStop();
}


//
// corHttpSuspend and then the answer on the loop's own thread after all
//
static void suspendAndAnswer(CorHttpConn* connP)
{
  corHttpSuspend(connP);
  echo(connP);
  corHttpResumeHere(connP);
}

COR_TEST(suspendedAndAnsweredHere)
{
  handler = suspendAndAnswer;
  serverStart();
  int fd = client();
  COR_CHECK_STR(ask(fd, "GET /1 HTTP/1.1\r\n\r\n"), OK("9", "GET /1 []"));
  COR_CHECK_STR(ask(fd, "GET /2 HTTP/1.1\r\n\r\n"), OK("9", "GET /2 []"));
  close(fd);
  serverStop();
}


static atomic_int holds;

static void hold(CorHttpConn* connP)
{
  if (corHttpHold(connP) == true)
  {
    kept = connP;
    atomic_fetch_add(&holds, 1);
  }
}

COR_TEST(held)
{
  handler     = bigAnswer;
  doneHandler = hold;
  serverInit(4);
  server.keepAliveTimeout = 1;
  serverRun();

  int fd = client();
  COR_CHECK_STR(ask(fd, "GET /1 HTTP/1.1\r\n\r\n"), OK("9", "GET /1 []"));
  say(fd, "GET /big HTTP/1.1\r\n\r\n");
  msleep(2200);                                                       // not read, not closed for being idle
  COR_CHECK_INT(requests, 1);
  corHttpHoldEnd(kept);
  msleep(50);
  COR_CHECK(bigIn(fd));                                               // written in pieces, and held behind it
  say(fd, "GET /2 HTTP/1.1\r\nConnection: close\r\n\r\n");
  msleep(50);
  COR_CHECK_INT(requests, 2);
  corHttpHoldEnd(kept);
  COR_CHECK_STR(answer(fd), CLOSED("9", "GET /2 []"));                // not one that closes
  COR_CHECK(ended(fd));
  serverStop();
  COR_CHECK_INT(holds, 2);

  CorHttpConn none = { 0 };
  COR_CHECK_INT(corHttpHold(&none), false);                           // outside of the done callback
}


// -----------------------------------------------------------------------------
//
// corHttpUpgrade
//
static int  upgraded = -1;
static char upgradeExtra[100];
static int  upgradeExtraLen;

static void upgradeTake(int fd, char* extra, int extraLen, void* cls)
{
  if (extraLen > 0)
    memcpy(upgradeExtra, extra, extraLen);
  upgradeExtraLen = extraLen;
  COR_CHECK_STR((char*) cls, "cls");
  upgraded = fd;
}

static void upgrade(CorHttpConn* connP)
{
  corHttpResponseStatus(connP, 101);
  corHttpResponseHeader(connP, "Upgrade", "raw");
  corHttpUpgrade(connP, upgradeTake, (void*) "cls");
}

static void upgradeTry(const char* text, const char* extra)
{
  char c = 0;
  int  fd;

  handler = upgrade;
  serverStart();
  fd = client();
  COR_CHECK_STR(ask(fd, text), "HTTP/1.1 101 Switching Protocols|Connection: Upgrade|Upgrade: raw|");
  serverStop();                                                       // the socket is not the server's any more
  COR_CHECK_INT(upgradeExtraLen, strlen(extra));
  COR_CHECK(memcmp(upgradeExtra, extra, strlen(extra)) == 0);
  say(fd, "x");
  msleep(20);
  COR_CHECK_INT(recv(upgraded, &c, 1, 0), 1);
  COR_CHECK_INT(c, 'x');
  close(upgraded);
  COR_CHECK(ended(fd));
}

COR_TEST(upgradeAlone)     { upgradeTry("GET /raw HTTP/1.1\r\nUpgrade: raw\r\nConnection: Upgrade\r\n\r\n",        "");      }
COR_TEST(upgradeWithBytes) { upgradeTry("GET /raw HTTP/1.1\r\nUpgrade: raw\r\nConnection: Upgrade\r\n\r\nhello",   "hello"); }
COR_TEST(upgradeWithBody)  { upgradeTry("GET /raw HTTP/1.1\r\nUpgrade: raw\r\nContent-Length: 2\r\n\r\nabhello",   "hello"); }


// -----------------------------------------------------------------------------
//
// A file as the body
//
#define FILE_SIZE 20000000

static char dirName[] = "/tmp/corHttpTest.XXXXXX";
static char fileName[40];
static int  fileOffset;
static int  fileLength;

static void fileAnswer(CorHttpConn* connP)
{
  corHttpResponseStatus(connP, 200);
  corHttpResponseFile(connP, open(fileName, O_RDONLY), fileOffset, fileLength);
}

static void fileMake(void)
{
  COR_CHECK(mkdtemp(dirName) != NULL);
  snprintf(fileName, sizeof(fileName), "%s/file", dirName);

  int   fd   = open(fileName, O_CREAT | O_WRONLY, 0600);
  char* data = (char*) malloc(FILE_SIZE);

  for (int ix = 0; ix < FILE_SIZE; ix++)
    data[ix] = ix % 251;
  COR_CHECK_INT(write(fd, data, FILE_SIZE), FILE_SIZE);
  free(data);
  close(fd);
}

static void fileRemove(void)
{
  unlink(fileName);
  rmdir(dirName);
}

static bool fileIn(int fd, int offset, int length)
{
  char* body;
  int   len;

  fileOffset = offset;
  fileLength = length;
  say(fd, "GET /file HTTP/1.1\r\n\r\n");
  msleep(50);                                                         // the socket fills up
  answerIn(fd, &body, &len);

  bool ok = (len == length);
  for (int ix = 0; (ix < len) && (ok == true); ix++)
    ok = (body[ix] == (char) ((offset + ix) % 251));
  free(body);
  return ok;
}

COR_TEST(file)
{
  char* body;
  int   len;

  fileMake();
  handler = fileAnswer;
  serverStart();

  int fd = client();
  COR_CHECK(fileIn(fd, 0, FILE_SIZE));
  COR_CHECK(fileIn(fd, 1000, 999));
  COR_CHECK(fileIn(fd, 0, 0));

  say(fd, "HEAD /file HTTP/1.1\r\n\r\n");                             // its length, and the next response right behind
  COR_CHECK_STR(lineIn(fd), "HTTP/1.1 200 OK");
  lineIn(fd);
  COR_CHECK_STR(lineIn(fd), "Content-Length: 0");
  COR_CHECK_STR(lineIn(fd), "");
  COR_CHECK(fileIn(fd, 10, 10));

  fileOffset = FILE_SIZE - 10;                                        // more promised than the file has
  fileLength = 100;
  say(fd, "GET /file HTTP/1.1\r\n\r\n");
  answerIn(fd, &body, &len);
  COR_CHECK_INT(len, 10);
  free(body);
  COR_CHECK(ended(fd));
  serverStop();
  fileRemove();
}


COR_TEST(fileToAClientThatIsGone)
{
  fileMake();
  handler = fileAnswer;
  serverStart();

  int fd     = client();
  fileLength = FILE_SIZE;
  say(fd, "GET /file HTTP/1.1\r\n\r\n");
  lineIn(fd);
  close(fd);
  until(server.activeConns == 0);
  COR_CHECK_INT(server.activeConns, 0);
  serverStop();
  fileRemove();
}


//
// What a client sends while a file or a stream is written to it is dropped: the connection ends with the response
//
COR_TEST(requestBehindAFile)
{
  char* body;
  int   len;

  fileMake();
  handler = fileAnswer;
  serverStart();

  int fd = client();
  fileLength = FILE_SIZE;
  say(fd, "GET /file HTTP/1.1\r\n\r\n");
  msleep(100);
  say(fd, "GET /file HTTP/1.1\r\n\r\n");
  msleep(50);
  answerIn(fd, &body, &len);
  COR_CHECK_INT(len, FILE_SIZE);
  free(body);
  COR_CHECK(ended(fd));
  serverStop();
  fileRemove();
}


// -----------------------------------------------------------------------------
//
// A stream as the body
//
static CorHttpStream* volatile stream;

static void streamAnswer(CorHttpConn* connP)
{
  corHttpResponseStatus(connP, 200);

  CorHttpStream* sP = corHttpResponseStream(connP);

  if (strcmp(connP->path.s, "/now") == 0)
  {
    corHttpStreamWrite(sP, "now", 3);
    corHttpStreamEnd(sP);
  }
  else
    stream = sP;
}

static CorHttpStream* streamAsk(int fd, const char* text)
{
  stream = NULL;
  say(fd, text);
  until(stream != NULL);
  return stream;
}

#define CHUNKED(body) "HTTP/1.1 200 OK|Transfer-Encoding: chunked|" body

COR_TEST(streamInChunks)
{
  handler = streamAnswer;
  serverStart();

  int fd = client();
  COR_CHECK_STR(ask(fd, "GET /now HTTP/1.1\r\n\r\n"), CHUNKED("now"));

  CorHttpStream* sP       = streamAsk(fd, "GET /stream HTTP/1.1\r\n\r\n");
  char           all[2000];
  int            len      = snprintf(all, sizeof(all), CHUNKED(""));

  for (int ix = 0; ix < 100; ix++)
  {
    char piece[20];
    int  pieceLen = snprintf(piece, sizeof(piece), "piece %d;", ix);

    COR_CHECK_INT(corHttpStreamWrite(sP, piece, pieceLen), true);
    len += snprintf(&all[len], sizeof(all) - len, "%s", piece);
    if (ix % 10 == 0)
      msleep(2);
  }
  corHttpStreamEnd(sP);
  COR_CHECK_STR(answer(fd), all);

  sP = streamAsk(fd, "GET /stream HTTP/1.1\r\n\r\n");                 // ended with nothing left to write
  COR_CHECK_INT(corHttpStreamWrite(sP, "abc", 3), true);
  msleep(20);
  corHttpStreamEnd(sP);
  COR_CHECK_STR(answer(fd), CHUNKED("abc"));
  close(fd);

  fd = client();                                                      // HTTP/1.0: the end of the connection is the end
  sP = streamAsk(fd, "GET /stream HTTP/1.0\r\n\r\n");
  corHttpStreamWrite(sP, "abc", 3);
  msleep(20);
  corHttpStreamWrite(sP, "def", 3);
  corHttpStreamEnd(sP);
  COR_CHECK_STR(answer(fd), "HTTP/1.1 200 OK|Connection: close|");
  COR_CHECK_STR(lineIn(fd), "abcdef");
  COR_CHECK(ended(fd));
  serverStop();
}


COR_TEST(streamToAClientThatIsGone)
{
  handler = streamAnswer;
  serverStart();

  int            fd = client();
  CorHttpStream* sP = streamAsk(fd, "GET /stream HTTP/1.1\r\n\r\n");
  bool           ok = true;

  COR_CHECK(corHttpStreamWrite(sP, "abc", 3));
  say(fd, "bytes that nobody asked for");
  msleep(20);
  close(fd);
  until((ok = corHttpStreamWrite(sP, "tick", 4)) == false);
  COR_CHECK_INT(ok, false);
  corHttpStreamEnd(sP);

  fd = client();                                                      // one that has read it all and says goodbye
  sP = streamAsk(fd, "GET /stream HTTP/1.1\r\n\r\n");
  while (*lineIn(fd) != 0)
    ;
  shutdown(fd, SHUT_WR);
  COR_CHECK(ended(fd));
  COR_CHECK_INT(corHttpStreamWrite(sP, "tick", 4), false);
  corHttpStreamEnd(sP);
  serverStop();
}


COR_TEST(streamToAClientThatDoesNotRead)
{
  handler = streamAnswer;
  serverStart();

  int            fd    = client();
  CorHttpStream* sP    = streamAsk(fd, "GET /stream HTTP/1.1\r\n\r\n");
  char*          data  = (char*) calloc(1, 65536);
  int            wrote = 0;

  while ((wrote < 100000000) && (corHttpStreamWrite(sP, data, 65536) == true))
  {
    wrote += 65536;
    if (wrote % (16 * 65536) == 0)
      msleep(1);                                                      // the loop takes them, until the socket is full
  }
  COR_CHECK(wrote >= COR_HTTP_STREAM_PENDING_MAX);
  COR_CHECK(wrote < 100000000);
  corHttpStreamEnd(sP);
  until(server.activeConns == 0);
  COR_CHECK_INT(server.activeConns, 0);                               // disconnected
  close(fd);
  free(data);
  serverStop();
}


COR_TEST(quietStream)
{
  handler = streamAnswer;
  serverInit(4);
  server.keepAliveTimeout = 1;
  serverRun();

  int            fd = client();
  CorHttpStream* sP = streamAsk(fd, "GET /stream HTTP/1.1\r\n\r\n");

  msleep(2300);
  COR_CHECK_INT(corHttpStreamWrite(sP, "late", 4), true);
  corHttpStreamEnd(sP);
  COR_CHECK_STR(answer(fd), CHUNKED("late"));
  close(fd);
  serverStop();
}


static void suspendWithStream(CorHttpConn* connP)
{
  corHttpSuspend(connP);
  corHttpResponseStatus(connP, 200);
  stream = corHttpResponseStream(connP);
  kept   = connP;
}

COR_TEST(streamOfASuspendedRequest)
{
  handler = suspendWithStream;
  serverStart();

  int fd = client();
  say(fd, "GET / HTTP/1.1\r\n\r\n");
  until(kept != NULL);
  COR_CHECK(corHttpStreamWrite(stream, "early", 5));                  // before its headers: waits for them
  msleep(50);
  corHttpResume(kept);
  corHttpStreamEnd(stream);
  COR_CHECK_STR(answer(fd), CHUNKED("early"));

  char* data = (char*) calloc(1, COR_HTTP_STREAM_PENDING_MAX);        // and more than it takes, before them
  kept = NULL;
  say(fd, "GET / HTTP/1.1\r\n\r\n");
  until(kept != NULL);
  COR_CHECK_INT(corHttpStreamWrite(stream, data, COR_HTTP_STREAM_PENDING_MAX), true);
  COR_CHECK_INT(corHttpStreamWrite(stream, data, 1), false);
  corHttpStreamEnd(stream);
  corHttpResume(kept);
  while (*lineIn(fd) != 0)
    ;
  COR_CHECK(ended(fd));
  free(data);
  serverStop();
}


//
// The server released with streams queued, and with one still being written
//
COR_TEST(releasedWithStreams)
{
  handler = streamAnswer;
  serverStart();

  int            fd = client();
  CorHttpStream* sP = streamAsk(fd, "GET /stream HTTP/1.1\r\n\r\n");

  corHttpStop(&server);
  pthread_join(loop, NULL);
  COR_CHECK_INT(corHttpStreamWrite(sP, "a", 1), false);
  corHttpStreamEnd(sP);
  corHttpRelease(&server);
  close(fd);
}


// -----------------------------------------------------------------------------
//
// corHttpAcceptShare
//
COR_TEST(acceptShare)
{
  CorHttpServer        serverV[3];
  CorHttpListenOptions handed = { NULL, false, true };
  CorHttpListenOptions reuse  = { "127.0.0.1", true, false };
  pthread_t            loopV[3];
  int                  fdV[210];

  COR_CHECK_INT(corHttpInitOptions(&serverV[0], 0, &reuse, 100, requestIn), CorHttpOk);
  COR_CHECK_INT(corHttpAcceptShare(serverV, 1), CorHttpOk);           // no group
  COR_CHECK(serverV[0].acceptV == NULL);
  COR_CHECK_INT(corHttpInitOptions(&serverV[1], 0, &handed, 100, requestIn), CorHttpOk);
  COR_CHECK_INT(serverV[1].listenFd, -1);
  COR_CHECK_INT(corHttpInitOptions(&serverV[2], portOf(serverV[0].listenFd), &reuse, 100, requestIn), CorHttpOk);
  COR_CHECK_INT(corHttpAcceptShare(serverV, 3), CorHttpOk);
  COR_CHECK_INT(serverV[2].listenFd, -1);                             // gave its listener up

  server.listenFd = serverV[0].listenFd;                              // for client()
  for (int ix = 0; ix < 3; ix++)
  {
    serverV[ix].doneCb = requestOver;
    pthread_create(&loopV[ix], NULL, loopThread, &serverV[ix]);
  }

  for (int ix = 0; ix < 210; ix++)
    fdV[ix] = client();
  for (int ix = 0; ix < 210; ix++)
    COR_CHECK_STR(ask(fdV[ix], "GET /a HTTP/1.1\r\n\r\n"), OK("9", "GET /a []"));
  for (int ix = 0; ix < 3; ix++)
    COR_CHECK_INT(serverV[ix].activeConns, 70);

  //
  // The other loops end first: what is dealt to them from now on is closed with them
  //
  for (int ix = 1; ix < 3; ix++)
  {
    corHttpStop(&serverV[ix]);
    pthread_join(loopV[ix], NULL);
  }
  int late[3];
  for (int ix = 0; ix < 3; ix++)
    late[ix] = client();
  until((serverV[1].handCount == 1) && (serverV[2].handCount == 1));
  COR_CHECK_INT(serverV[1].handCount, 1);

  corHttpStop(&serverV[0]);
  pthread_join(loopV[0], NULL);
  for (int ix = 0; ix < 3; ix++)
    corHttpRelease(&serverV[ix]);
  for (int ix = 0; ix < 3; ix++)
    COR_CHECK(ended(late[ix]));
  for (int ix = 0; ix < 210; ix++)
    close(fdV[ix]);
}


#if defined(__linux__)    // mocks
// -----------------------------------------------------------------------------
//
// What the system can refuse
//
static int failAt;                               // the call that fails, counted from 1
static int failErrno;
static int calls;

static bool fails(void)
{
  if (++calls != failAt)
    return false;
  errno = failErrno;
  return true;
}

static void*   failCalloc(size_t n, size_t size)                                     { return fails() ? NULL : __real_calloc(n, size);                     }
static void*   failRealloc(void* p, size_t size)                                     { return fails() ? NULL : __real_realloc(p, size);                    }
static int     failSocket(int domain, int type, int protocol)                        { return fails() ? -1 : __real_socket(domain, type, protocol);        }
static int     failFcntl(int fd, int cmd, int arg)                                   { return fails() ? -1 : __real_fcntl(fd, cmd, arg);                   }
static int     failListen(int fd, int backlog)                                       { return fails() ? -1 : __real_listen(fd, backlog);                   }
static int     failEventfd(unsigned int count, int flags)                            { return fails() ? -1 : __real_eventfd(count, flags);                 }
static int     failCreate(int flags)                                                 { return fails() ? -1 : __real_epoll_create1(flags);                  }
static int     failCtl(int epollFd, int op, int fd, struct epoll_event* eventP)      { return fails() ? -1 : __real_epoll_ctl(epollFd, op, fd, eventP);    }
static int     failWait(int epollFd, struct epoll_event* eventV, int max, int ms)    { return fails() ? -1 : __real_epoll_wait(epollFd, eventV, max, ms);  }
static int     failAccept(int fd, struct sockaddr* addrP, socklen_t* lenP, int f)    { return fails() ? -1 : __real_accept4(fd, addrP, lenP, f);           }
static ssize_t failSend(int fd, const void* buf, size_t size, int flags)             { return fails() ? -1 : __real_send(fd, buf, size, flags);            }
static ssize_t failSendfile(int outFd, int inFd, off_t* offsetP, size_t size)        { return fails() ? -1 : __real_sendfile(outFd, inFd, offsetP, size);  }

static ssize_t failRead(int fd, void* buf, size_t size)                              // not the reads of an eventfd
{
  return ((size != 8) && fails()) ? -1 : __real_read(fd, buf, size);
}

static int failSetsockopt(int fd, int level, int option, const void* valueP, socklen_t valueLen)
{
  return ((option == SO_REUSEPORT) && fails()) ? -1 : __real_setsockopt(fd, level, option, valueP, valueLen);
}

static void failNext(int at, int error)
{
  calls     = 0;
  failAt    = at;
  failErrno = error;
}

static void mocksOff(void)
{
  callocMock        = NULL;
  mallocMock        = NULL;
  reallocMock       = NULL;
  fcntlMock         = NULL;
  listenMock        = NULL;
  eventfdMock       = NULL;
  epoll_create1Mock = NULL;
  epoll_ctlMock     = NULL;
  epoll_waitMock    = NULL;
  accept4Mock       = NULL;
  sendMock          = NULL;
  sendfileMock      = NULL;
  readMock          = NULL;
  setsockoptMock    = NULL;
  socketMock        = NULL;
}


//
// initFails - and the caller may release the server, by when its descriptors are somebody else's
//
static void initFails(CorHttpStatus expected)
{
  CorHttpListenOptions reuse = { "127.0.0.1", true, false };
  int                  others[8];

  COR_CHECK_INT(corHttpInitOptions(&server, 0, &reuse, 4, echo), expected);
  COR_CHECK_INT(calls, failAt);
  mocksOff();

  for (int ix = 0; ix < 8; ix++)
    others[ix] = dup(0);
  corHttpRelease(&server);
  for (int ix = 0; ix < 8; ix++)
  {
    COR_CHECK(isOpen(others[ix]));
    close(others[ix]);
  }
}

COR_TEST(initRefused)
{
  failNext(1, ENOMEM);      callocMock        = failCalloc;     initFails(CorHttpOutOfMemory);
  failNext(1, EMFILE);      socketMock        = failSocket;     initFails(CorHttpError);
  failNext(1, EINVAL);      setsockoptMock    = failSetsockopt; initFails(CorHttpError);
  failNext(1, EADDRINUSE);  listenMock        = failListen;     initFails(CorHttpError);
  failNext(1, EBADF);       fcntlMock         = failFcntl;      initFails(CorHttpError);
  failNext(2, EBADF);       fcntlMock         = failFcntl;      initFails(CorHttpError);
  failNext(1, EMFILE);      epoll_create1Mock = failCreate;     initFails(CorHttpError);
  failNext(1, ENOSPC);      epoll_ctlMock     = failCtl;        initFails(CorHttpError);
  failNext(1, EMFILE);      eventfdMock       = failEventfd;    initFails(CorHttpError);
  failNext(2, ENOSPC);      epoll_ctlMock     = failCtl;        initFails(CorHttpError);
}


COR_TEST(acceptShareRefused)
{
  CorHttpServer serverV[2];

  for (int ix = 0; ix < 2; ix++)
  {
    CorHttpListenOptions handed = { NULL, false, true };

    COR_CHECK_INT(corHttpInitOptions(&serverV[0], 0, &loopback, 4, echo), CorHttpOk);
    COR_CHECK_INT(corHttpInitOptions(&serverV[1], 0, &handed, 4, echo), CorHttpOk);
    failNext(1, EMFILE);
    if (ix == 0)
      eventfdMock = failEventfd;
    else
      epoll_ctlMock = failCtl;
    COR_CHECK_INT(corHttpAcceptShare(serverV, 2), CorHttpError);
    mocksOff();
    corHttpRelease(&serverV[0]);
    corHttpRelease(&serverV[1]);
  }
}


COR_TEST(loopWait)
{
  serverInit(4);
  corHttpStop(&server);
  atomic_store(&server.stopped, false);                               // the eventfd is left: the wait returns at once

  failNext(1, EBADF);
  epoll_waitMock = failWait;
  COR_CHECK_INT(corHttpServe(&server), CorHttpError);

  failNext(1, EINTR);
  serverRun();
  int fd = client();
  COR_CHECK_STR(ask(fd, "GET /a HTTP/1.1\r\n\r\n"), OK("9", "GET /a []"));
  close(fd);
  serverStop();
}


//
// refusedOnce - a request on a connection, with one call that fails in it: served all the same, or the connection closed
//
static void refusedOnce(const char* what, const char* text, bool served)
{
  serverStart();
  until(loopRuns);
  int  fd = client();
  char c;

  say(fd, text);
  if (served == true)
  {
    COR_CHECK_INT(recv(fd, &c, 1, 0), 1);
    close(fd);
  }
  else
    COR_CHECK(ended(fd));

  if (COR_CHECK_INT(calls >= failAt, true) == false)
    COR_CHECK_STR(what, "called");
  mocksOff();
  serverStop();
}
#endif  // mocks


#define GET "GET /a HTTP/1.1\r\n\r\n"

#if defined(__linux__)    // mocks
static int failAdd(int epollFd, int op, int fd, struct epoll_event* eventP)
{
  return ((op == EPOLL_CTL_ADD) && (eventP->data.ptr != NULL) && (eventP->data.ptr != &server) && fails()) ? -1 : __real_epoll_ctl(epollFd, op, fd, eventP);
}

static void* failResponse(size_t size)           // the malloc of a rendered response, not of a connection's buffer
{
  return ((size < 1000) && (size > 160) && fails()) ? NULL : __real_malloc(size);
}

static void bodyOf200(CorHttpConn* connP)
{
  static char body[200];

  corHttpResponseStatus(connP, 200);
  corHttpResponseBody(connP, body, sizeof(body));
}

COR_TEST(connectionRefused)
{
  failNext(1, EINTR);   accept4Mock   = failAccept;   refusedOnce("accept, interrupted", GET, true);
  failNext(1, ENOSPC);  epoll_ctlMock = failAdd;      refusedOnce("epoll add",           GET, false);
  failNext(1, EINTR);   readMock      = failRead;     refusedOnce("read, interrupted",   GET, true);
  failNext(1, EIO);     readMock      = failRead;     refusedOnce("read",                GET, false);
  failNext(1, EINTR);   sendMock      = failSend;     refusedOnce("send, interrupted",   GET, true);
  failNext(1, EPIPE);   sendMock      = failSend;     refusedOnce("send",                GET, false);

  handler = bodyOf200;
  failNext(1, ENOMEM);  mallocMock    = failResponse; refusedOnce("response",            GET, false);
}


COR_TEST(continueRefused)
{
  failNext(1, EPIPE);
  sendMock = failSend;
  refusedOnce("send 100", "POST / HTTP/1.1\r\nContent-Length: 1\r\nExpect: 100-continue\r\n\r\n", false);
}


// The answer without memory (memoryShortSend): what the socket holds of the request is read and dropped, for it to arrive
#define SHORT_HEAD "HTTP/1.1 503 Service Unavailable|Connection: close|Retry-After: 5|Content-Type: application/json|Content-Length: 123|"

COR_TEST(noMemoryForTheRequest)
{
  static char text[20001];

  memset(text, 'x', 20000);
  failNext(1, ENOMEM);
  reallocMock = failRealloc;
  serverStart();
  int fd = client();
  say(fd, text);
  COR_CHECK(strncmp(answer(fd), SHORT_HEAD, sizeof(SHORT_HEAD) - 1) == 0);
  COR_CHECK(ended(fd));
  mocksOff();
  fd = client();
  COR_CHECK_STR(ask(fd, GET), OK("9", "GET /a []"));                     // the server is well
  close(fd);
  serverStop();
}


COR_TEST(fileRefused)
{
  int errorV[] = { EINTR, EIO };

  fileMake();
  handler    = fileAnswer;
  fileLength = 100;
  for (int ix = 0; ix < 2; ix++)
  {
    char* body;
    int   len;

    failNext(1, errorV[ix]);
    sendfileMock = failSendfile;
    serverStart();
    int fd = client();
    say(fd, GET);
    answerIn(fd, &body, &len);
    COR_CHECK_INT(len, (ix == 0) ? 100 : 0);
    free(body);
    close(fd);
    mocksOff();
    serverStop();
  }
  fileRemove();
}


//
// The headers are out, and the socket fails with the body
//
static void* failFrame(size_t size)              // chunkFrame's: 1000 bytes and their frame
{
  return ((size == 1032) && fails()) ? NULL : __real_malloc(size);
}

COR_TEST(streamRefused)
{
  char data[1000] = { 0 };

  for (int ix = 0; ix < 2; ix++)
  {
    handler = streamAnswer;
    serverStart();
    int            fd = client();
    CorHttpStream* sP = streamAsk(fd, GET);

    while (*lineIn(fd) != 0)
      ;
    failNext(1, (ix == 0) ? EPIPE : ENOMEM);
    if (ix == 0)
      sendMock = failSend;
    else
      mallocMock = failFrame;
    corHttpStreamWrite(sP, data, sizeof(data));
    COR_CHECK(ended(fd));
    mocksOff();
    corHttpStreamEnd(sP);
    serverStop();
  }
}


//
// What a client sends while its response is written: the read of it can be interrupted, and can fail
//
COR_TEST(readWhileStreaming)
{
  int errorV[] = { EINTR, EIO };

  handler = streamAnswer;
  for (int ix = 0; ix < 2; ix++)
  {
    serverStart();
    int            fd = client();
    CorHttpStream* sP = streamAsk(fd, GET);

    while (*lineIn(fd) != 0)
      ;
    failNext(1, errorV[ix]);
    readMock = failRead;
    say(fd, "x");
    until(calls > 0);
    msleep(20);
    COR_CHECK_INT(corHttpStreamWrite(sP, "a", 1), (ix == 0));
    corHttpStreamEnd(sP);
    close(fd);
    mocksOff();
    serverStop();
  }
}


//
// The pieces of a large answer: the send that goes on with it fails
//
COR_TEST(largeAnswerRefused)
{
  handler = bigAnswer;
  serverStart();
  int fd = client();
  say(fd, "GET /big HTTP/1.1\r\n\r\n");
  until(requests == 1);
  msleep(100);
  failNext(1, EPIPE);
  sendMock = failSend;

  char* body;
  int   len;
  answerIn(fd, &body, &len);
  COR_CHECK(len < BIG);
  free(body);
  mocksOff();
  close(fd);
  serverStop();
}


//
// No descriptor left for a new connection: the listener is left alone for a while instead of the loop asking again and
// again, and the client is served once there is one
//
static atomic_int accepts;
static int        acceptsRefused;

static int noDescriptor(int fd, struct sockaddr* addrP, socklen_t* lenP, int flags)
{
  if (atomic_fetch_add(&accepts, 1) < acceptsRefused)
  {
    errno = EMFILE;
    return -1;
  }
  return __real_accept4(fd, addrP, lenP, flags);
}

COR_TEST(noDescriptorForAConnection)
{
  acceptsRefused = 1000000000;
  accept4Mock    = noDescriptor;
  serverStart();
  int fd = client();
  say(fd, GET);
  msleep(300);
  COR_CHECK(accepts > 0);
  COR_CHECK(accepts < 5);
  acceptsRefused = 0;
  COR_CHECK_STR(answer(fd), OK("9", "GET /a []"));
  close(fd);
  serverStop();
}


//
// The process is short of memory (corMemoryShort): a request gets a 503 that is ready, the callback never sees it, and no
// connection is accepted until there is memory again
//

COR_TEST(shortOfMemory)
{
  serverStart();
  int one  = client();
  int head = client();
  COR_CHECK_STR(ask(one, GET), OK("9", "GET /a []"));
  COR_CHECK_STR(ask(head, GET), OK("9", "GET /a []"));
  int served = requests;

  atomic_store(&corMemoryWaiting, 1);

  COR_CHECK_STR(ask(one, GET),
                SHORT_HEAD "{\"type\":\"about:blank\",\"title\":\"Service Unavailable\",\"status\":503,\"detail\":\"out of memory for the moment: nothing was done\"}");
  COR_CHECK(ended(one));

  char buf[400];
  say(head, "HEAD /a HTTP/1.1\r\n\r\n");
  int len = bytesIn(head, buf, sizeof(buf));
  COR_CHECK((len > 4) && (memcmp(&buf[len - 4], "\r\n\r\n", 4) == 0));     // no body

  int two = client();                                                 // in the backlog
  say(two, GET);
  msleep(1500);                                                       // longer than a sweep
  COR_CHECK_INT(requests, served);
  COR_CHECK_INT(server.activeConns, 0);

  atomic_store(&corMemoryWaiting, 0);
  COR_CHECK_STR(answer(two), OK("9", "GET /a []"));
  close(two);
  serverStop();
}


COR_TEST(noDescriptorForAGroup)
{
  CorHttpServer        serverV[2];
  CorHttpListenOptions handed = { NULL, false, true };
  pthread_t            loopV[2];

  corHttpInitOptions(&serverV[0], 0, &loopback, 4, requestIn);
  corHttpInitOptions(&serverV[1], 0, &handed, 4, requestIn);
  COR_CHECK_INT(corHttpAcceptShare(serverV, 2), CorHttpOk);
  serverV[0].doneCb = serverV[1].doneCb = requestOver;
  server.listenFd   = serverV[0].listenFd;
  acceptsRefused    = 1000000000;
  accept4Mock       = noDescriptor;
  for (int ix = 0; ix < 2; ix++)
    pthread_create(&loopV[ix], NULL, loopThread, &serverV[ix]);

  int fd = client();
  say(fd, GET);
  msleep(300);
  COR_CHECK(accepts < 5);
  acceptsRefused = 0;
  COR_CHECK_STR(answer(fd), OK("9", "GET /a []"));
  close(fd);

  failNext(1, EINTR);
  accept4Mock = failAccept;
  fd = client();                                                      // to the other loop: served
  COR_CHECK_STR(ask(fd, GET), OK("9", "GET /a []"));
  close(fd);
  close(client());                                                    // the first loop's turn

  for (int ix = 0; ix < 2; ix++)
  {
    corHttpStop(&serverV[ix]);
    pthread_join(loopV[ix], NULL);
    corHttpRelease(&serverV[ix]);
  }
}


COR_TEST(noMemoryToDeal)
{
  CorHttpServer        serverV[2];
  CorHttpListenOptions handed = { NULL, false, true };
  pthread_t            thread;

  corHttpInitOptions(&serverV[0], 0, &loopback, 4, requestIn);
  corHttpInitOptions(&serverV[1], 0, &handed, 4, requestIn);
  COR_CHECK_INT(corHttpAcceptShare(serverV, 2), CorHttpOk);
  serverV[0].acceptNext = 1;
  server.listenFd       = serverV[0].listenFd;
  failNext(1, ENOMEM);
  reallocMock = failRealloc;
  pthread_create(&thread, NULL, loopThread, &serverV[0]);
  COR_CHECK(ended(client()));                                         // no loop to have it
  mocksOff();
  corHttpStop(&serverV[0]);
  pthread_join(thread, NULL);
  corHttpRelease(&serverV[0]);
  corHttpRelease(&serverV[1]);
}


//
// The interim 100 cannot be written because the client reads nothing: the loop goes on, and so does the request
//
static ssize_t no100(int fd, const void* buf, size_t size, int flags)
{
  if ((size == 25) && (fails() == true))
    return -1;
  return __real_send(fd, buf, size, flags);
}

COR_TEST(continueNotSent)
{
  failNext(1, EAGAIN);
  sendMock = no100;
  serverStart();
  int fd = client();
  say(fd, "POST /a HTTP/1.1\r\nContent-Length: 1\r\nExpect: 100-continue\r\n\r\n");
  until(calls == 1);
  msleep(20);
  COR_CHECK_INT(calls, 1);
  COR_CHECK_STR(ask(fd, "x"), OK("11", "POST /a [x]"));
  close(fd);
  mocksOff();
  serverStop();
}


//
// A client that takes a large answer slowly is not idle
//
static atomic_long clockAhead;                   // seconds

static int clockMocked(clockid_t clock, struct timespec* tsP)
{
  int r = __real_clock_gettime(clock, tsP);

  tsP->tv_sec += clockAhead;
  return r;
}

COR_TEST(slowReader)
{
  handler            = bigAnswer;
  clock_gettimeMock  = clockMocked;
  serverStart();

  int   fd   = client();
  char* buf  = (char*) malloc(4000000);
  int   got  = 0;

  say(fd, "GET /big HTTP/1.1\r\n\r\n");
  until(requests == 1);
  msleep(100);

  while (true)                                                        // 4 MB every 20 of the server's seconds, with a timeout of 30
  {
    int n = bytesIn(fd, buf, (BIG - got > 4000000) ? 4000000 : BIG - got);

    got += n;
    if ((n == 0) || (got >= BIG))
      break;
    msleep(50);
    clockAhead += 20;
    corEventfdSignal(server.resumeFd);                                // a turn of the loop, and its sweep
    msleep(50);
  }
  COR_CHECK_INT(got, BIG);
  free(buf);
  close(fd);
  serverStop();
}


//
// The events of one turn of the loop, given: the first closes a connection, the second accepts another - that gets the
// place of the first - and the third was for the first
//
static struct epoll_event  turnV[4];
static int                 turnN;
static int                 turns;

static int turnWait(int epollFd, struct epoll_event* eventV, int max, int timeout)
{
  (void) epollFd;
  (void) max;
  (void) timeout;

  if (turns++ == 0)
  {
    memcpy(eventV, turnV, turnN * sizeof(turnV[0]));
    return turnN;
  }

  corHttpStop(&server);
  return 0;
}

static void turn(int n)
{
  turnN          = n;
  turns          = 0;
  atomic_store(&server.stopped, false);
  COR_CHECK_INT(corHttpServe(&server), CorHttpOk);
}


COR_TEST(eventOfAConnectionThatIsGone)
{
  char c;

  epoll_waitMock = turnWait;
  serverInit(4);
  int one = client();
  turnV[0].events   = EPOLLIN;
  turnV[0].data.ptr = NULL;
  turn(1);
  COR_CHECK_INT(server.activeConns, 1);

  int two = client();
  turnV[0].events   = EPOLLHUP;
  turnV[0].data.ptr = &server.connPool[0];
  turnV[1].events   = EPOLLIN;
  turnV[1].data.ptr = NULL;
  turnV[2].events   = EPOLLHUP;
  turnV[2].data.ptr = &server.connPool[0];
  turn(3);
  COR_CHECK_INT(server.activeConns, 1);
  COR_CHECK_INT(recv(two, &c, 1, MSG_DONTWAIT), -1);                  // still connected
  COR_CHECK((errno == EAGAIN) || (errno == EWOULDBLOCK));
  COR_CHECK(ended(one));

  turnV[0].events   = EPOLLHUP;                                       // closed, and nobody in its place
  turnV[1].events   = EPOLLIN | EPOLLHUP;
  turnV[1].data.ptr = &server.connPool[0];
  turn(2);
  COR_CHECK_INT(server.activeConns, 0);
  COR_CHECK(ended(two));
  corHttpRelease(&server);
}


//
// ... and of a connection that has been set aside since (corHttpSuspend, corHttpHold): it is not the loop's
//
COR_TEST(eventOfAConnectionSetAside)
{
  epoll_waitMock = turnWait;
  handler        = suspend;
  serverInit(4);
  int fd = client();
  turnV[0].events   = EPOLLIN;
  turnV[0].data.ptr = NULL;
  turn(1);
  say(fd, GET);
  turnV[0].data.ptr = &server.connPool[0];
  turnV[1].events   = EPOLLHUP;
  turnV[1].data.ptr = &server.connPool[0];
  turn(2);
  COR_CHECK_INT(server.activeConns, 1);
  COR_CHECK(kept == &server.connPool[0]);
  COR_CHECK_INT(dones, 0);
  corHttpRelease(&server);
  close(fd);
}
#endif  // mocks
