// s-lz4cat: fast LZ4 decompressor (LZ4 frame format, legacy frames, skippable frames).
//
// Usage:
//   s-lz4cat [file.lz4]    # decompress file (or STDIN when none or "-") to STDOUT
//
// Whole blocks are read into memory and decoded with wide (16 byte) copies,
// the same approach the reference lz4 uses. Every length and offset is bounds
// checked, so corrupted input causes an error, never an out of bounds access.
//
// Limitations:
// - checksums (header, block, content) are skipped, not verified
// - frames that need an external dictionary are rejected

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


typedef uint8_t u8;

static const uint32_t MagicModern       = 0x184D2204;
static const uint32_t MagicLegacy       = 0x184C2102;
static const uint32_t MagicSkippableMin = 0x184D2A50; // ... 0x184D2A5F
static const size_t   History           = 64 * 1024;  // max match distance
static const size_t   LegacyBlockSize   = 8 * 1024 * 1024;
static const size_t   Slack             = 64;  // wild copies may run this far past a buffer's logical end
static const size_t   ReadBufferSize    = 1024 * 1024;


static void error(const char* msg)
{
  fprintf(stderr, "ERROR: %s\n", msg);
  exit(1);
}


static void* allocate(size_t size)
{
  void* p = calloc(1, size);
  if (!p)
    error("out of memory");
  return p;
}


static inline uint32_t readLE32(const u8* p)
{
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}


static inline bool isMagic(uint32_t v)
{
  return v == MagicModern || v == MagicLegacy || (v & 0xFFFFFFF0) == MagicSkippableMin;
}


// ==================== I/O ====================


static int    inFd = 0;
static u8*    inBuffer;
static size_t inPos = 0;
static size_t inLength = 0;


// read until "size" bytes arrived or EOF
static size_t readFd(u8* dst, size_t size)
{
  size_t done = 0;
  while (done < size)
  {
    ssize_t r = read(inFd, dst + done, size - done);
    if (r < 0)
    {
      if (errno == EINTR)
        continue;
      error("cannot read input");
    }
    if (r == 0)
      break;
    done += (size_t)r;
  }
  return done;
}


// copy the next "size" input bytes to dst, returns fewer only at EOF
static size_t getBytes(u8* dst, size_t size)
{
  size_t done = inLength - inPos;
  if (done > size)
    done = size;
  memcpy(dst, inBuffer + inPos, done);
  inPos += done;
  if (done == size)
    return done;

  // buffer is drained: big requests bypass it
  if (size - done >= ReadBufferSize)
    return done + readFd(dst + done, size - done);

  inLength = readFd(inBuffer, ReadBufferSize);
  inPos    = size - done < inLength ? size - done : inLength;
  memcpy(dst + done, inBuffer, inPos);
  return done + inPos;
}


static void getExactly(u8* dst, size_t size)
{
  if (getBytes(dst, size) != size)
    error("unexpected end of input");
}


static void skipBytes(size_t size)
{
  u8 scratch[4096];
  while (size > 0)
  {
    size_t chunk = size < sizeof(scratch) ? size : sizeof(scratch);
    getExactly(scratch, chunk);
    size -= chunk;
  }
}


static void writeOut(const u8* data, size_t size)
{
  while (size > 0)
  {
    ssize_t w = write(1, data, size);
    if (w < 0)
    {
      if (errno == EINTR)
        continue;
      error("cannot write output");
    }
    data += w;
    size -= (size_t)w;
  }
}


// ==================== LZ4 BLOCK DECODER ====================


static inline void copy8 (u8* dst, const u8* src) { memcpy(dst, src,  8); }
static inline void copy16(u8* dst, const u8* src) { memcpy(dst, src, 16); }

// copy 16 bytes at a time until dst reaches end (may write up to 15 bytes past end)
static inline void wildCopy16(u8* dst, const u8* src, u8* end)
{
  do
  {
    copy16(dst, src);
    dst += 16;
    src += 16;
  } while (dst < end);
}


// Decode one compressed block ip[0..size) to op. Matches may reach back to
// "lowest" (start of the history). Both buffers need Slack spare bytes past
// iend/oend. Returns the new output position.
static u8* decodeBlock(const u8* ip, size_t size, u8* op, u8* const oend, const u8* const lowest)
{
  const u8* const iend = ip + size;

  for (;;)
  {
    if (ip >= iend)
      error("corrupted block");
    const unsigned token = *ip++;

    // literals
    size_t length = token >> 4;
    if (length == 15)
    {
      unsigned s;
      do
      {
        if (ip >= iend)
          error("corrupted block");
        s = *ip++;
        length += s;
      } while (s == 255);
    }
    if (length > (size_t)(iend - ip) || length > (size_t)(oend - op))
      error("corrupted block");
    if (length <= 16)
      copy16(op, ip);
    else
      wildCopy16(op, ip, op + length);
    op += length;
    ip += length;

    // the last sequence has literals only
    if (ip == iend)
      return op;

    // match offset
    if (iend - ip < 2)
      error("corrupted block");
    const size_t offset = (size_t)ip[0] | ((size_t)ip[1] << 8);
    ip += 2;
    if (offset == 0 || offset > (size_t)(op - lowest))
      error("invalid offset");

    // match length
    length = token & 15;
    if (length == 15)
    {
      unsigned s;
      do
      {
        if (ip >= iend)
          error("corrupted block");
        s = *ip++;
        length += s;
      } while (s == 255);
    }
    length += 4;
    if (length > (size_t)(oend - op))
      error("corrupted block");

    // copy match
    const u8* match = op - offset;
    u8* const end = op + length;
    if (offset >= 16)
    {
      wildCopy16(op, match, end);
    }
    else if (offset >= 8)
    {
      do
      {
        copy8(op, match);
        op += 8;
        match += 8;
      } while (op < end);
    }
    else
    {
      // short repeating pattern: lay down 8 bytes one at a time, then copy
      // 8-byte chunks from the nearest distance that is a multiple of offset
      for (int i = 0; i < 8; i++)
        op[i] = match[i];
      const size_t distance = offset * ((8 + offset - 1) / offset);
      for (u8* p = op + 8; p < end; p += 8)
        copy8(p, p - distance);
    }
    op = end;
  }
}


// ==================== FRAMES ====================


// output buffer: [History bytes of previous output][current block][Slack]
static u8*    outBuffer   = NULL;
static size_t outCapacity = 0; // max block size outBuffer was made for
static u8*    blockBuffer = NULL;
static size_t blockCapacity = 0;


static void reserveBuffers(size_t maxDecoded, size_t maxCompressed)
{
  if (maxDecoded > outCapacity)
  {
    free(outBuffer);
    outBuffer   = (u8*)allocate(History + maxDecoded + Slack);
    outCapacity = maxDecoded;
  }
  if (maxCompressed > blockCapacity)
  {
    free(blockBuffer);
    blockBuffer   = (u8*)allocate(maxCompressed + Slack);
    blockCapacity = maxCompressed;
  }
}


// keep the newest History bytes of [start - historyLength, start + produced) in front of start
static size_t keepHistory(u8* start, size_t historyLength, size_t produced)
{
  size_t total = historyLength + produced;
  size_t keep  = total < History ? total : History;
  memmove(start - keep, start + produced - keep, keep);
  return keep;
}


static void decodeFrame()
{
  u8 descriptor[2];
  getExactly(descriptor, 2);
  const u8 flags = descriptor[0];
  if ((flags >> 6) != 1)
    error("unsupported frame version");
  if (flags & 1)
    error("frames that need a dictionary are not supported");

  const bool independent        = (flags & 0x20) != 0;
  const bool hasBlockChecksum   = (flags & 0x10) != 0;
  const bool hasContentSize     = (flags & 0x08) != 0;
  const bool hasContentChecksum = (flags & 0x04) != 0;

  const unsigned blockSizeId = (descriptor[1] >> 4) & 7;
  if (blockSizeId < 4)
    error("invalid block size");
  const size_t maxBlockSize = (size_t)64 * 1024 << (2 * (blockSizeId - 4));

  // content size (ignored) + header checksum (not verified)
  skipBytes((hasContentSize ? 8 : 0) + 1);

  reserveBuffers(maxBlockSize, maxBlockSize);
  u8* const start = outBuffer + History;
  size_t historyLength = 0;

  for (;;)
  {
    u8 sizeBytes[4];
    getExactly(sizeBytes, 4);
    uint32_t blockSize = readLE32(sizeBytes);
    if (blockSize == 0)
      break; // end mark

    const bool isUncompressed = (blockSize & 0x80000000) != 0;
    blockSize &= 0x7FFFFFFF;
    if (blockSize > maxBlockSize)
      error("block too large");

    size_t produced;
    if (isUncompressed)
    {
      getExactly(start, blockSize);
      produced = blockSize;
    }
    else
    {
      getExactly(blockBuffer, blockSize);
      u8* end = decodeBlock(blockBuffer, blockSize, start, start + maxBlockSize,
                            start - (independent ? 0 : historyLength));
      produced = (size_t)(end - start);
    }
    writeOut(start, produced);

    if (!independent)
      historyLength = keepHistory(start, historyLength, produced);

    if (hasBlockChecksum)
      skipBytes(4);
  }

  if (hasContentChecksum)
    skipBytes(4);
}


// legacy frames run until EOF or until the next frame's magic number,
// returns true when "nextMagic" holds the start of another frame
static bool decodeLegacyFrame(uint32_t* nextMagic)
{
  const size_t maxCompressed = LegacyBlockSize + LegacyBlockSize / 255 + 16;
  reserveBuffers(LegacyBlockSize, maxCompressed);
  u8* const start = outBuffer + History;

  for (;;)
  {
    u8 sizeBytes[4];
    size_t got = getBytes(sizeBytes, 4);
    if (got == 0)
      return false;
    if (got != 4)
      error("unexpected end of input");

    const uint32_t blockSize = readLE32(sizeBytes);
    if (isMagic(blockSize))
    {
      *nextMagic = blockSize;
      return true;
    }
    if (blockSize > maxCompressed)
      error("block too large");

    getExactly(blockBuffer, blockSize);
    u8* end = decodeBlock(blockBuffer, blockSize, start, start + LegacyBlockSize, start);
    writeOut(start, (size_t)(end - start));
  }
}


// ==================== COMMAND-LINE HANDLING ====================


int main(int argc, const char* argv[])
{
  // first command-line parameter is the input file, "-" (or none) stands for STDIN
  if (argc >= 2 && strcmp(argv[1], "-") != 0)
  {
    inFd = open(argv[1], O_RDONLY);
    if (inFd < 0)
      error("file not found");
  }
  inBuffer = (u8*)allocate(ReadBufferSize);

  u8 magicBytes[4];
  if (getBytes(magicBytes, 4) != 4)
    error("invalid signature");
  uint32_t magic = readLE32(magicBytes);

  // decode all concatenated frames
  for (;;)
  {
    if (magic == MagicModern)
    {
      decodeFrame();
    }
    else if (magic == MagicLegacy)
    {
      if (decodeLegacyFrame(&magic))
        continue;
      break;
    }
    else if ((magic & 0xFFFFFFF0) == MagicSkippableMin)
    {
      u8 sizeBytes[4];
      getExactly(sizeBytes, 4);
      skipBytes(readLE32(sizeBytes));
    }
    else
    {
      error("invalid signature");
    }

    size_t got = getBytes(magicBytes, 4);
    if (got == 0)
      break;
    if (got != 4)
      error("unexpected end of input");
    magic = readLE32(magicBytes);
  }

  return 0;
}
