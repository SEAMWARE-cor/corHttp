//
// FILE            corHttpParse.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// Request parsing, in place.
//
// The parser writes NUL terminators INTO the read buffer and points the request
// slices at it. That is what makes it zero-copy, and it is also what makes the
// order of the two steps below load-bearing.
//
// A request arrives in pieces on a non-blocking socket, so SOMETHING has to
// decide when it is whole. The obvious arrangement - parse what is there, and
// return "again" if it runs out - cannot work here, because by then the parse
// has already overwritten delimiters with NULs. A header value is terminated by
// writing over the byte after it, which is the CR of its own CRLF; where the
// sender used a bare LF, that byte IS the line terminator, and the re-parse
// after the next read can no longer find the end of the line. The request then
// never completes and the connection sits until the idle sweep takes it.
//
// So everything up to the end of the request is READ first: the lines are
// checked, the slices recorded, and the length of the body found, with nothing
// written. Only when the last byte is there are the terminators put in.
//
// WHERE THE REQUEST ENDS has to be beyond doubt. A proxy in front of this
// server decides it too, and where the two disagree a client can hide a second
// request inside the first (request smuggling, RFC 9112 § 11.2). So what two
// recipients can read in two ways is refused, not repaired: a Content-Length
// that is not digits or comes with two values, a Transfer-Encoding beside it,
// a space before a colon, a folded line, a CR that ends no line.
//
#include <limits.h>                              // INT_MAX
#include <stdint.h>                              // int64_t
#include <string.h>                              // memchr, memcmp, memcpy, memmove, strlen
#include <strings.h>                             // strncasecmp

#include "corAlloc/corAlloc.h"                   // corAlloc

#include "corHttp/CorHttp.h"                     // CorHttpConn, CorHttpStatus
#include "corHttp/corHttpInternal.h"             // Own interface



// -----------------------------------------------------------------------------
//
// tokenChar - the characters of a method and of a header name (RFC 9110 § 5.6.2)
//
static const char tokenChar[256] =
{
  ['!'] = 1, ['#'] = 1, ['$'] = 1, ['%'] = 1, ['&'] = 1, ['\''] = 1, ['*'] = 1, ['+'] = 1, ['-'] = 1, ['.'] = 1, ['^'] = 1, ['_'] = 1, ['`'] = 1, ['|'] = 1, ['~'] = 1,
  ['0' ... '9'] = 1, ['A' ... 'Z'] = 1, ['a' ... 'z'] = 1
};



// -----------------------------------------------------------------------------
//
// Framing - what the header section says about the end of the request and of the connection
//
typedef struct Framing
{
  int64_t  contentLength;                        // -1: no such header; more than an int holds: INT_MAX + 1
  bool     chunked;
  bool     close;
  bool     keepAlive;
  bool     expectContinue;
  bool     host;
} Framing;



// -----------------------------------------------------------------------------
//
// lineEnd - find the end of a line, tolerating a bare LF
//
// Returns the start of the NEXT line and sets *lenP to the length of this one
// WITHOUT its terminator. NULL: the line has a CR that does not end it - what
// comes after such a CR is a new line to some recipients and not to others.
//
// RFC 9112 § 2.2 requires CRLF and allows a recipient to accept a bare LF; we
// accept it, because rejecting it turns a hand-typed curl or a netcat probe
// into a parse error for no gain in correctness.
//
// Only for lines known to be there whole: the header section's.
//
static inline char* lineEnd(char* line, char* end, int* lenP)
{
  char* lf = (char*) memchr(line, '\n', end - line);
  char* cr = (char*) memchr(line, '\r', lf - line);

  if (cr == NULL)
    *lenP = (int) (lf - line);
  else if (cr == lf - 1)
    *lenP = (int) (cr - line);
  else
    return NULL;

  return lf + 1;
}



// -----------------------------------------------------------------------------
//
// requestLine - "METHOD <path>[?<query>] HTTP/1.x"
//
// The version is optional. White space inside of the path or the query, or
// anything behind the version, is not guessed at (RFC 9112 § 3.2).
//
static bool requestLine(CorHttpConn* connP, char* line, int lineLen)
{
  char* p     = line;
  char* end   = line + lineLen;

  while ((p < end) && (tokenChar[(unsigned char) *p] != 0))
    p++;

  if ((p == line) || (p == end) || (*p != ' '))
    return false;

  connP->method.s   = line;
  connP->method.len = (int) (p - line);

  while ((p < end) && (*p == ' '))
    p++;

  connP->path.s = p;
  while ((p < end) && ((unsigned char) *p > ' ') && (*p != '?') && (*p != 0x7f))
    p++;
  connP->path.len = (int) (p - connP->path.s);

  if ((p < end) && (*p == '?'))
  {
    p++;

    connP->query.s = p;
    while ((p < end) && ((unsigned char) *p > ' ') && (*p != 0x7f))
      p++;
    connP->query.len = (int) (p - connP->query.s);
  }

  if ((p < end) && (*p != ' '))                  // a control character
    return false;

  while ((p < end) && (*p == ' '))
    p++;
  while ((end > p) && (end[-1] == ' '))
    end--;

  connP->version.s   = p;
  connP->version.len = (int) (end - p);

  if (connP->version.len == 0)
    return true;

  return (connP->version.len == 8) && (memcmp(p, "HTTP/1.", 7) == 0) && (p[7] >= '0') && (p[7] <= '9');
}



// -----------------------------------------------------------------------------
//
// headerLine - "Key: value", without the white space around the value
//
// No white space before the colon (RFC 9112 § 5.1), and none at the start of
// the line: that is a line folded into the one before it (§ 5.2).
//
static inline bool headerLine(char* line, int lineLen, CorHttpSlice* keyP, CorHttpSlice* valueP)
{
  char* p   = line;
  char* end = line + lineLen;

  while ((p < end) && (tokenChar[(unsigned char) *p] != 0))
    p++;

  if ((p == line) || (p == end) || (*p != ':'))
    return false;

  keyP->s   = line;
  keyP->len = (int) (p - line);

  p++;
  while ((p < end) && ((*p == ' ') || (*p == '\t')))
    p++;
  while ((end > p) && ((end[-1] == ' ') || (end[-1] == '\t')))
    end--;

  valueP->s   = p;
  valueP->len = (int) (end - p);

  return true;
}



// -----------------------------------------------------------------------------
//
// contentLength - digits and nothing else; the same header again must say the same
//
static bool contentLength(Framing* framingP, CorHttpSlice* valueP)
{
  int64_t length = 0;

  if (valueP->len == 0)
    return false;

  for (int ix = 0; ix < valueP->len; ix++)
  {
    if ((valueP->s[ix] < '0') || (valueP->s[ix] > '9'))
      return false;

    length = length * 10 + (valueP->s[ix] - '0');
    if (length > INT_MAX)
      length = (int64_t) INT_MAX + 1;            // too long, however long it is
  }

  if ((framingP->contentLength != -1) && (framingP->contentLength != length))
    return false;

  framingP->contentLength = length;
  return true;
}



// -----------------------------------------------------------------------------
//
// connectionOptions - the "close" and "keep-alive" of a Connection header, a comma-separated list
//
static void connectionOptions(Framing* framingP, CorHttpSlice* valueP)
{
  char* p   = valueP->s;
  char* end = valueP->s + valueP->len;

  while (p < end)
  {
    while ((p < end) && ((*p == ' ') || (*p == '\t') || (*p == ',')))
      p++;

    char* option = p;

    while ((p < end) && (*p != ' ') && (*p != '\t') && (*p != ','))
      p++;

    if ((p - option == 5) && (strncasecmp(option, "close", 5) == 0))
      framingP->close = true;
    else if ((p - option == 10) && (strncasecmp(option, "keep-alive", 10) == 0))
      framingP->keepAlive = true;
  }
}



// -----------------------------------------------------------------------------
//
// framingHeader - is this one of the headers that the framing depends on? false: it is, and it is refused
//
// The body is either as long as Content-Length says or chunked. No other
// transfer coding is known here, and none is combined with chunked.
//
static inline bool framingHeader(Framing* framingP, CorHttpSlice* keyP, CorHttpSlice* valueP)
{
  switch (keyP->len)
  {
  case 4:
    if (strncasecmp(keyP->s, "Host", 4) == 0)
    {
      if (framingP->host == true)
        return false;                            // RFC 9112 § 3.2: which of the two?
      framingP->host = true;
    }
    break;

  case 6:
    if ((strncasecmp(keyP->s, "Expect", 6) == 0) && (valueP->len == 12) && (strncasecmp(valueP->s, "100-continue", 12) == 0))
      framingP->expectContinue = true;
    break;

  case 10:
    if (strncasecmp(keyP->s, "Connection", 10) == 0)
      connectionOptions(framingP, valueP);
    break;

  case 14:
    if (strncasecmp(keyP->s, "Content-Length", 14) == 0)
      return contentLength(framingP, valueP);
    break;

  case 17:
    if (strncasecmp(keyP->s, "Transfer-Encoding", 17) == 0)
    {
      if ((framingP->chunked == true) || (valueP->len != 7) || (strncasecmp(valueP->s, "chunked", 7) != 0))
        return false;
      framingP->chunked = true;
    }
    break;
  }

  return true;
}



// -----------------------------------------------------------------------------
//
// uriParams - split the query string on & and =
//
// NOT percent-decoded here. The decoding rules differ per parameter in
// NGSI-LD - a value that is itself a URL, a q-filter carrying its own '=' -
// and a parser that decoded eagerly would destroy the distinction between a
// delimiter and an encoded one before the layer that knows which is which ever
// saw it.
//
// Split on a COPY, which is the one place this parser gives up zero-copy and
// does so deliberately. Splitting in place means writing a NUL over the first
// '=', and the raw query string is then truncated at its first parameter -
// while callers legitimately want BOTH: the parameters, and the query exactly
// as it arrived, to forward verbatim to another context source. The copy costs
// one small allocation from the per-request pool on requests that have a query,
// and it is the difference between the two views being available and one of
// them silently destroying the other.
//
static void uriParams(CorHttpConn* connP)
{
  if ((connP->query.s == NULL) || (connP->query.len == 0))
    return;

  char* copy = corAlloc(&connP->alloc, connP->query.len + 1);

  if (copy == NULL)
  {
    connP->uriParamsTruncated = true;            // no params rather than a broken query
    return;
  }

  memcpy(copy, connP->query.s, connP->query.len);
  copy[connP->query.len] = 0;

  char* p   = copy;
  char* end = copy + connP->query.len;

  while (p < end)
  {
    if (connP->uriParams >= COR_HTTP_MAX_URI_PARAMS)
    {
      connP->uriParamsTruncated = true;
      return;
    }

    CorHttpKeyValue* kvP = &connP->uriParam[connP->uriParams];

    kvP->key.s = p;
    while ((p < end) && (*p != '=') && (*p != '&'))
      p++;
    kvP->key.len = (int) (p - kvP->key.s);

    if ((p < end) && (*p == '='))
    {
      *p = 0;
      p++;

      kvP->value.s = p;
      while ((p < end) && (*p != '&'))
        p++;
      kvP->value.len = (int) (p - kvP->value.s);

      if (p < end)
      {
        *p = 0;
        p++;
      }
    }
    else
    {
      //
      // A parameter with no '=' is present with an empty value, not absent -
      // "?local" and "?local=" mean the same thing, and neither means "no
      // local". The empty string is a literal rather than a slice of the
      // buffer: there is nothing in the buffer to point at.
      //
      kvP->value.s   = (char*) "";
      kvP->value.len = 0;

      if (p < end)
      {
        *p = 0;
        p++;
      }
    }

    connP->uriParams++;
  }
}



// -----------------------------------------------------------------------------
//
// headerSectionEnd - first byte after the blank line, or NULL if it has not arrived
//
// Reads only. Accepts CRLFCRLF and LFLF, and the mixed forms in between, for
// the same reason lineEnd() does. What has been searched is not searched again
// when more has arrived (connP->scanned).
//
static char* headerSectionEnd(CorHttpConn* connP, char* buf, char* end)
{
  char* p = connP->buf + connP->scanned;

  if (p < buf)
    p = buf;

  while ((p = (char*) memchr(p, '\n', end - p)) != NULL)
  {
    if ((p + 1 < end) && (p[1] == '\n'))
      return p + 2;

    if ((p + 2 < end) && (p[1] == '\r') && (p[2] == '\n'))
      return p + 3;

    if (p + 2 >= end)
      break;                                     // its next line is not here yet: from this LF on, next time

    p++;
  }

  connP->scanned = (int) (((p != NULL) ? p : end) - connP->buf);
  return NULL;
}



// -----------------------------------------------------------------------------
//
// chunkLine - a line of a chunked body: CRLF, no bare LF, and not longer than anybody needs
//
static CorHttpStatus chunkLine(char* line, char* end, int* lenP)
{
  char* lf = (char*) memchr(line, '\n', end - line);

  if (lf == NULL)
    return (end - line > 8192) ? CorHttpParseError : CorHttpAgain;

  if ((lf == line) || (memchr(line, '\r', lf - line) != lf - 1))
    return CorHttpParseError;

  *lenP = (int) (lf - line) - 1;
  return CorHttpOk;
}



// -----------------------------------------------------------------------------
//
// chunkSize - "<hex digits>[;extensions]"; the extensions are not used
//
static CorHttpStatus chunkSize(char* line, int lineLen, int* sizeP)
{
  int64_t size = 0;
  int     ix   = 0;

  for (; ix < lineLen; ix++)
  {
    char c = line[ix];
    int  digit;

    if      ((c >= '0') && (c <= '9'))  digit = c - '0';
    else if ((c >= 'a') && (c <= 'f'))  digit = c - 'a' + 10;
    else if ((c >= 'A') && (c <= 'F'))  digit = c - 'A' + 10;
    else                                break;

    size = size * 16 + digit;
    if (size > INT_MAX)
      return CorHttpTooLarge;
  }

  if (ix == 0)
    return CorHttpParseError;

  while ((ix < lineLen) && ((line[ix] == ' ') || (line[ix] == '\t')))
    ix++;

  if ((ix < lineLen) && (line[ix] != ';'))
    return CorHttpParseError;

  *sizeP = (int) size;
  return CorHttpOk;
}



// -----------------------------------------------------------------------------
//
// chunksCheck - is the chunked body whole? Reads only
//
// The chunks found whole are not looked at again when more has arrived (connP->chunkScanned: the
// first of the others, from the start of the body).
//
static CorHttpStatus chunksCheck(CorHttpConn* connP, char* body, char* end, int64_t bytesMax)
{
  char* p = body + connP->chunkScanned;

  while (true)
  {
    int           lineLen;
    int           size;
    CorHttpStatus s = chunkLine(p, end, &lineLen);

    if ((s != CorHttpOk) || ((s = chunkSize(p, lineLen, &size)) != CorHttpOk))
      return s;

    p += lineLen + 2;

    if (size == 0)
      break;

    if ((p - connP->buf) + (int64_t) size + 2 > bytesMax)
      return CorHttpTooLarge;

    if (end - p < (int64_t) size + 2)
      return CorHttpAgain;

    p += size;
    if ((p[0] != '\r') || (p[1] != '\n'))
      return CorHttpParseError;

    p += 2;
    connP->chunkScanned = (int) (p - body);
  }

  //
  // The trailer section: header lines, checked and dropped (RFC 9110 § 6.5.1), up to an empty one
  //
  char* trailers = p;

  while (true)
  {
    CorHttpSlice  key;
    CorHttpSlice  value;
    int           lineLen;
    CorHttpStatus s = chunkLine(p, end, &lineLen);

    if (s != CorHttpOk)
      return s;

    if (lineLen == 0)
      break;

    if ((headerLine(p, lineLen, &key, &value) == false) || (p - trailers > 8192))
      return CorHttpParseError;

    p += lineLen + 2;
  }

  connP->requestEnd = (int) (p + 2 - connP->buf);
  return CorHttpOk;
}



// -----------------------------------------------------------------------------
//
// chunksJoin - the chunks of a checked body moved together, over their size lines: one body, in place
//
static void chunksJoin(CorHttpConn* connP, char* body)
{
  char* from = body;
  char* to   = body;

  while (true)
  {
    char* lf   = (char*) memchr(from, '\n', connP->buf + connP->requestEnd - from);
    int   size = 0;

    chunkSize(from, (int) (lf - 1 - from), &size);
    if (size == 0)
      break;

    memmove(to, lf + 1, size);
    to   += size;
    from  = lf + 1 + size + 2;
  }

  if (to > body)
  {
    connP->body.s   = body;
    connP->body.len = (int) (to - body);
    *to = 0;
  }
}



// -----------------------------------------------------------------------------
//
// requestRead - the header section checked and recorded, the end of the request found. Nothing is written
//
static CorHttpStatus requestRead(CorHttpConn* connP, char* buf, char* headerEnd, char* end, bool* chunkedP)
{
  Framing framing = { -1, false, false, false, false, false };
  int     lineLen;
  char*   line    = buf;
  char*   next    = lineEnd(line, headerEnd, &lineLen);

  if ((next == NULL) || (requestLine(connP, line, lineLen) == false))
    return CorHttpParseError;

  while (true)
  {
    CorHttpSlice key;
    CorHttpSlice value;

    line = next;
    next = lineEnd(line, headerEnd, &lineLen);

    if (next == NULL)
      return CorHttpParseError;

    if (lineLen == 0)                            // the empty line that ends the header section
      break;

    if ((headerLine(line, lineLen, &key, &value) == false) || (framingHeader(&framing, &key, &value) == false))
      return CorHttpParseError;

    //
    // Past the limit the line is still CHECKED and only dropped - stopping here would miss what it says
    // about the body. The flag lets the caller answer 431 instead of silently serving a request whose
    // headers it never saw.
    //
    if (connP->headers >= COR_HTTP_MAX_HEADERS)
    {
      connP->headersTruncated = true;
      continue;
    }

    connP->header[connP->headers].key   = key;
    connP->header[connP->headers].value = value;
    connP->headers++;
  }

  //
  // HTTP/1.1 is keep-alive unless it says otherwise; 1.0 is the reverse.
  //
  bool http10 = (connP->version.len == 8) && (connP->version.s[7] == '0');

  connP->keepAlive  = (framing.close == false) && ((http10 == false) || (framing.keepAlive == true));
  connP->requestEnd = (int) (headerEnd - connP->buf);        // no body: the request ends with its blank line

  //
  // The most bytes that a request can have: what its buffer may grow to (corHttpConnBufGrow)
  //
  int     cap      = (connP->serverP != NULL) ? connP->serverP->maxRequestSize : 0;
  int64_t bytesMax = (cap <= 0) ? INT_MAX - 2 : (cap > connP->bufSize - 2) ? cap : connP->bufSize - 2;

  *chunkedP = framing.chunked;

  if (framing.chunked == true)
  {
    //
    // RFC 9112 § 6.1: with a Content-Length as well it is a request with two ends; HTTP/1.0 has no chunks, and
    // what passed it on may not have seen them
    //
    if ((framing.contentLength != -1) || (http10 == true) || (connP->version.len == 0))
      return CorHttpParseError;

    CorHttpStatus s = chunksCheck(connP, headerEnd, end, bytesMax);

    if (s == CorHttpAgain)
      connP->expectContinue = framing.expectContinue;

    return s;
  }

  if (framing.contentLength == -1)
    return CorHttpOk;

  connP->contentLength = (framing.contentLength > INT_MAX) ? INT_MAX : (int) framing.contentLength;

  //
  // A body the server has already decided it will not accept is not read at
  // all. The request goes up WITHOUT it, and the caller - which knows what a
  // refusal should look like, and this library does not - answers from the
  // Content-Length header, which is still there.
  //
  // The connection cannot survive it: the rest of the body is on its way and
  // would be read as the start of the next request. So it is answered and
  // closed, which is what `Connection: close` on that answer says.
  //
  if ((cap > 0) && (framing.contentLength > cap))
  {
    connP->bodyRefused = true;
    connP->keepAlive   = false;
    return CorHttpOk;
  }

  if (connP->requestEnd + framing.contentLength > bytesMax)
    return CorHttpTooLarge;

  if (end - headerEnd < framing.contentLength)
  {
    //
    // The headers are all here and the body is not - which is exactly the
    // moment a client that sent `Expect: 100-continue` is waiting for an
    // answer before it sends one. Say so on the way out; the loop does the
    // writing. Forgetting this does not fail, it STALLS: curl waits a second
    // and sends the body anyway, so the symptom is a suite that passes slowly.
    // (An HTTP/1.0 client does not know the interim answer: RFC 9110 § 10.1.1.)
    //
    connP->expectContinue = (framing.expectContinue == true) && (http10 == false);
    return CorHttpAgain;
  }

  connP->requestEnd += connP->contentLength;
  return CorHttpOk;
}



// -----------------------------------------------------------------------------
//
// corHttpParse -
//
CorHttpStatus corHttpParse(CorHttpConn* connP)
{
  char* buf = connP->buf;
  char* end = buf + connP->bufUsed;

  corHttpRequestClear(connP);

  //
  // Empty lines ahead of the request line are skipped (RFC 9112 § 2.2): some clients end a body with a CRLF
  // that is not part of it
  //
  while ((buf < end) && ((*buf == '\n') || ((*buf == '\r') && ((buf + 1 == end) || (buf[1] == '\n')))))
    buf++;

  //
  // Step one, read-only: is the whole request here? Until it is, not a byte of
  // the buffer may be modified - see the note at the top of this file.
  //
  char* headerEnd = headerSectionEnd(connP, buf, end);

  if (headerEnd == NULL)
    return CorHttpAgain;

  connP->scanned = (int) (headerEnd - connP->buf) - 3;      // found at once if this is not the last look at it

  if (memchr(buf, 0, headerEnd - buf) != NULL)
    return CorHttpParseError;

  bool          chunked = false;
  CorHttpStatus s       = requestRead(connP, buf, headerEnd, end, &chunked);

  if (s != CorHttpOk)
  {
    bool expectContinue = connP->expectContinue;

    corHttpRequestClear(connP);
    connP->expectContinue = expectContinue;
    return s;
  }

  //
  // Step two: the terminators. Reached exactly once per request. Each is written over the byte behind its
  // slice, a delimiter that is not needed any more.
  //
  connP->method.s[connP->method.len] = 0;
  connP->path.s[connP->path.len]     = 0;
  if (connP->query.s != NULL)
    connP->query.s[connP->query.len] = 0;
  connP->version.s[connP->version.len] = 0;

  for (int ix = 0; ix < connP->headers; ix++)
  {
    CorHttpKeyValue* kvP = &connP->header[ix];

    kvP->key.s[kvP->key.len]     = 0;
    kvP->value.s[kvP->value.len] = 0;
  }

  uriParams(connP);

  if (chunked == true)
    chunksJoin(connP, headerEnd);
  else if ((connP->contentLength > 0) && (connP->bodyRefused == false))
  {
    connP->body.s   = headerEnd;
    connP->body.len = connP->contentLength;

    //
    // Terminate the body too, so that a caller can hand it to a JSON parser that expects a C string without
    // copying it first. The byte behind it is inside the allocation - corHttpConnBufGrow keeps one spare for
    // exactly this. If it is taken - the client sent more than the request - what is there moves up by one.
    //
    int behind = connP->bufUsed - connP->requestEnd;

    if (behind > 0)
    {
      memmove(&connP->body.s[connP->body.len + 1], &connP->body.s[connP->body.len], behind);
      connP->bufUsed++;
      connP->requestEnd++;
    }

    connP->body.s[connP->body.len] = 0;
  }

  return CorHttpOk;
}



// -----------------------------------------------------------------------------
//
// corHttpHeader -
//
const char* corHttpHeader(CorHttpConn* connP, const char* key)
{
  int keyLen = strlen(key);

  for (int ix = 0; ix < connP->headers; ix++)
  {
    if ((connP->header[ix].key.len == keyLen) && (strncasecmp(connP->header[ix].key.s, key, keyLen) == 0))
      return connP->header[ix].value.s;
  }

  return NULL;
}



// -----------------------------------------------------------------------------
//
// corHttpUriParam -
//
// Case SENSITIVE, unlike the header lookup: header names are case-insensitive
// per RFC 9110 § 5.1 and URI parameter names are not.
//
const char* corHttpUriParam(CorHttpConn* connP, const char* key)
{
  int keyLen = strlen(key);

  for (int ix = 0; ix < connP->uriParams; ix++)
  {
    if ((connP->uriParam[ix].key.len == keyLen) && (memcmp(connP->uriParam[ix].key.s, key, keyLen) == 0))
      return connP->uriParam[ix].value.s;
  }

  return NULL;
}
