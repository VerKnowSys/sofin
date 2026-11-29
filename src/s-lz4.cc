// s-lz4: fast LZ4 compressor, writes the standard LZ4 frame format.
//
// Usage:
//   s-lz4 [flags] [input] [output]   # STDIN/STDOUT when input/output is missing or "-"
//
// Flags:
//   -0          store only, no compression
//   -1, -2      fast greedy matching (like "lz4 -1")
//   -3 ... -9   hash chain matching with lazy evaluation (like "lz4 -3" ... "lz4 -9"), default: 9
//   -f          overwrite an existing output file
//   -h          help
//
// Output is decodable by any LZ4 tool: independent 4 MB blocks, no checksums.

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


typedef uint8_t u8;

static const size_t BlockSize    = 4 * 1024 * 1024;
static const size_t MinMatch     = 4;
static const size_t LastLiterals = 5;    // a block ends with at least 5 literals
static const size_t MfLimit      = 12;   // the last match starts at least 12 bytes before the end
static const size_t MaxDistance  = 65535;
static const int    FastHashLog  = 16;
static const int    ChainHashLog = 15;
static const int    DefaultLevel = 9;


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


static inline uint32_t read32(const u8* p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint64_t read64(const u8* p) { uint64_t v; memcpy(&v, p, 8); return v; }

static inline uint32_t hash32(uint32_t v, int bits) { return (v * 2654435761U) >> (32 - bits); }


// number of equal bytes at p and match, p never passes limit
static inline size_t countMatch(const u8* p, const u8* match, const u8* const limit)
{
  const u8* const start = p;
  while (p + 8 <= limit)
  {
    uint64_t diff = read64(p) ^ read64(match);
    if (diff)
    {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
      return (size_t)(p - start) + (__builtin_clzll(diff) >> 3);
#else
      return (size_t)(p - start) + (__builtin_ctzll(diff) >> 3);
#endif
    }
    p += 8;
    match += 8;
  }
  while (p < limit && *p == *match)
  {
    p++;
    match++;
  }
  return (size_t)(p - start);
}


// ==================== SEQUENCE ENCODING ====================


static inline u8* writeLength(u8* op, size_t length)
{
  while (length >= 255)
  {
    *op++ = 255;
    length -= 255;
  }
  *op++ = (u8)length;
  return op;
}


static inline u8* emitSequence(u8* op, const u8* literals, size_t numLiterals, size_t offset, size_t matchLength)
{
  u8* token = op++;
  if (numLiterals >= 15)
  {
    *token = 15 << 4;
    op = writeLength(op, numLiterals - 15);
  }
  else
  {
    *token = (u8)(numLiterals << 4);
  }
  memcpy(op, literals, numLiterals);
  op += numLiterals;

  *op++ = (u8)offset;
  *op++ = (u8)(offset >> 8);

  matchLength -= MinMatch;
  if (matchLength >= 15)
  {
    *token |= 15;
    op = writeLength(op, matchLength - 15);
  }
  else
  {
    *token |= (u8)matchLength;
  }
  return op;
}


static inline u8* emitLastLiterals(u8* op, const u8* literals, size_t numLiterals)
{
  if (numLiterals >= 15)
  {
    *op++ = 15 << 4;
    op = writeLength(op, numLiterals - 15);
  }
  else
  {
    *op++ = (u8)(numLiterals << 4);
  }
  memcpy(op, literals, numLiterals);
  return op + numLiterals;
}


// ==================== FAST (GREEDY) COMPRESSOR ====================


static size_t compressFast(const u8* const src, const size_t size, u8* const dst, uint32_t* const table)
{
  u8* op = dst;
  const u8* anchor = src;
  if (size < MfLimit + 1)
    return (size_t)(emitLastLiterals(op, anchor, size) - dst);

  const u8* const mfLimit    = src + size - MfLimit;
  const u8* const matchLimit = src + size - LastLiterals;
  memset(table, 0, sizeof(uint32_t) << FastHashLog);

  const u8* ip = src + 1;
  while (ip < mfLimit)
  {
    // find a match, skipping faster through data that doesn't compress
    const u8* match;
    unsigned attempts = 1 << 6;
    for (;;)
    {
      const uint32_t h = hash32(read32(ip), FastHashLog);
      match = src + table[h];
      table[h] = (uint32_t)(ip - src);
      if ((size_t)(ip - match) <= MaxDistance && read32(match) == read32(ip))
        break;
      ip += attempts++ >> 6;
      if (ip >= mfLimit)
        goto done;
    }

    // extend backwards
    while (ip > anchor && match > src && ip[-1] == match[-1])
    {
      ip--;
      match--;
    }

    const size_t length = MinMatch + countMatch(ip + MinMatch, match + MinMatch, matchLimit);
    op = emitSequence(op, anchor, (size_t)(ip - anchor), (size_t)(ip - match), length);
    ip += length;
    anchor = ip;

    if (ip < mfLimit)
      table[hash32(read32(ip - 2), FastHashLog)] = (uint32_t)(ip - 2 - src);
  }

done:
  op = emitLastLiterals(op, anchor, (size_t)(src + size - anchor));
  return (size_t)(op - dst);
}


// ==================== HASH CHAIN COMPRESSOR ====================


struct HashChain
{
  uint32_t head [1 << ChainHashLog]; // newest position for each hash
  uint16_t chain[1 << 16];           // distance to the previous position with the same hash
  uint32_t nextToUpdate;
};


// add all positions before "target" to the hash chains
static inline void insertUpTo(HashChain* hc, const u8* src, uint32_t target)
{
  for (uint32_t pos = hc->nextToUpdate; pos < target; pos++)
  {
    const uint32_t h = hash32(read32(src + pos), ChainHashLog);
    size_t delta = pos - hc->head[h];
    if (delta == 0 || delta > MaxDistance)
      delta = MaxDistance + 1; // anything past MaxDistance ends a chain; stored as 0
    hc->chain[pos & 0xFFFF] = (uint16_t)delta;
    hc->head[h] = pos;
  }
  if (target > hc->nextToUpdate)
    hc->nextToUpdate = target;
}


// longest match for position pos, returns its length (0 if none) and stores its offset
static inline size_t findLongestMatch(HashChain* hc, const u8* src, uint32_t pos, const u8* matchLimit,
                                      unsigned attempts, size_t* offset)
{
  insertUpTo(hc, src, pos);

  const u8* const ip = src + pos;
  const uint32_t first4 = read32(ip);
  const size_t maxLength = (size_t)(matchLimit - ip);
  size_t best = 0;
  uint32_t candidate = hc->head[hash32(first4, ChainHashLog)];

  while (attempts-- > 0)
  {
    const size_t distance = pos - candidate;
    if (distance == 0 || distance > MaxDistance)
      break;

    const u8* match = src + candidate;
    // cheap reject: the byte that would make it longer than the best so far
    if (match[best] == ip[best] && read32(match) == first4)
    {
      const size_t length = MinMatch + countMatch(ip + MinMatch, match + MinMatch, matchLimit);
      if (length > best)
      {
        best = length;
        *offset = distance;
        if (length >= maxLength)
          break;
      }
    }

    const uint16_t delta = hc->chain[candidate & 0xFFFF];
    if (delta == 0 || delta > candidate)
      break;
    candidate -= delta;
  }
  return best >= MinMatch ? best : 0;
}


static size_t compressChain(const u8* const src, const size_t size, u8* const dst, HashChain* const hc,
                            const unsigned attempts, const bool lazy)
{
  u8* op = dst;
  if (size < MfLimit + 1)
    return (size_t)(emitLastLiterals(op, src, size) - dst);

  memset(hc->head, 0, sizeof(hc->head));
  hc->nextToUpdate = 0;

  const uint32_t mfLimit    = (uint32_t)(size - MfLimit);
  const u8* const matchLimit = src + size - LastLiterals;
  uint32_t anchor = 0;
  uint32_t pos = 1;

  while (pos < mfLimit)
  {
    size_t offset = 0;
    size_t length = findLongestMatch(hc, src, pos, matchLimit, attempts, &offset);
    if (length == 0)
    {
      pos++;
      continue;
    }

    // lazy evaluation: emit a literal instead when the next position matches longer
    if (lazy)
    {
      while (pos + 1 < mfLimit && pos + length < size - LastLiterals)
      {
        size_t nextOffset = 0;
        size_t nextLength = findLongestMatch(hc, src, pos + 1, matchLimit, attempts, &nextOffset);
        if (nextLength <= length)
          break;
        pos++;
        length = nextLength;
        offset = nextOffset;
      }
    }

    // extend backwards
    while (pos > anchor && pos > offset && src[pos - 1] == src[pos - 1 - offset])
    {
      pos--;
      length++;
    }

    op = emitSequence(op, src + anchor, pos - anchor, offset, length);
    pos += (uint32_t)length;
    anchor = pos;
  }

  op = emitLastLiterals(op, src + anchor, size - anchor);
  return (size_t)(op - dst);
}


// ==================== I/O ====================


static int inFd  = 0;
static int outFd = 1;


static size_t readFull(u8* dst, size_t size)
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


static void writeOut(const u8* data, size_t size)
{
  while (size > 0)
  {
    ssize_t w = write(outFd, data, size);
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


static void writeLE32(u8* p, uint32_t v)
{
  p[0] = (u8)v;
  p[1] = (u8)(v >> 8);
  p[2] = (u8)(v >> 16);
  p[3] = (u8)(v >> 24);
}


static void compressStream(int level)
{
  // magic, FLG (version 01, independent blocks), BD (4 MB blocks), header checksum
  static const u8 frameHeader[7] = { 0x04, 0x22, 0x4D, 0x18, 0x60, 0x70, 0x73 };
  writeOut(frameHeader, sizeof(frameHeader));

  u8* const input  = (u8*)allocate(BlockSize);
  u8* const output = (u8*)allocate(4 + BlockSize + BlockSize / 255 + 16);
  uint32_t*  fastTable = level >= 1 && level <= 2 ? (uint32_t*)allocate(sizeof(uint32_t) << FastHashLog) : NULL;
  HashChain* chain     = level >= 3 ? (HashChain*)allocate(sizeof(HashChain)) : NULL;

  // hash chain levels: 3 => 4 attempts ... 9 => 256 attempts, lazy matching from level 6
  const unsigned attempts = level >= 3 ? 1u << (level - 1) : 0;
  const bool lazy = level >= 6;

  size_t numRead;
  while ((numRead = readFull(input, BlockSize)) > 0)
  {
    size_t compressed = numRead; // level 0: store
    if (fastTable)
      compressed = compressFast(input, numRead, output + 4, fastTable);
    else if (chain)
      compressed = compressChain(input, numRead, output + 4, chain, attempts, lazy);

    if (compressed < numRead)
    {
      writeLE32(output, (uint32_t)compressed);
      writeOut(output, 4 + compressed);
    }
    else
    {
      // incompressible: store as-is, flagged by the highest bit
      u8 sizeBytes[4];
      writeLE32(sizeBytes, (uint32_t)numRead | 0x80000000);
      writeOut(sizeBytes, 4);
      writeOut(input, numRead);
    }
  }

  // end mark
  static const u8 endMark[4] = { 0, 0, 0, 0 };
  writeOut(endMark, sizeof(endMark));

  free(input);
  free(output);
  free(fastTable);
  free(chain);
}


// ==================== COMMAND-LINE HANDLING ====================


static void showHelp(const char* program)
{
  printf("s-lz4: fast LZ4 compressor, output is compatible with LZ4\n"
    "\n"
    "Basic usage:\n"
    "  %s [flags] [input] [output]\n"
    "\n"
    "This program writes to STDOUT if output isn't specified\n"
    "and reads from STDIN if input isn't specified, either.\n"
    "\n"
    "Examples:\n"
    "  %s   < abc.txt > abc.txt.lz4    # use STDIN and STDOUT\n"
    "  %s     abc.txt > abc.txt.lz4    # read from file and write to STDOUT\n"
    "  %s     abc.txt   abc.txt.lz4    # read from and write to file\n"
    "  cat abc.txt | %s - abc.txt.lz4  # read from STDIN and write to file\n"
    "  %s -6  abc.txt   abc.txt.lz4    # compression level 6 (instead of default %d)\n"
    "  %s -f  abc.txt   abc.txt.lz4    # overwrite an existing file\n"
    "  %s -f7 abc.txt   abc.txt.lz4    # compression level 7 and overwrite an existing file\n"
    "\n"
    "Flags:\n"
    "  -0, -1 ... -9   Set compression level, default: %d (see below)\n"
    "  -h              Display this help message\n"
    "  -f              Overwrite an existing file\n"
    "\n"
    "Compression levels:\n"
    " -0               No compression\n"
    " -1 ... -2        Fast greedy matching\n"
    " -3 ... -5        Hash chain matching, check 4 to 16 matches\n"
    " -6 ... -9        Hash chain matching with lazy evaluation, check 32 to 256 matches\n",
    program, program, program, program, program, program, DefaultLevel, program, program, DefaultLevel);
}


int main(int argc, const char* argv[])
{
  // show help if no parameters and stdin isn't a pipe
  if (argc == 1 && isatty(0))
  {
    showHelp(argv[0]);
    return 0;
  }

  int  level     = DefaultLevel;
  bool overwrite = false;

  // parse flags
  int nextArgument = 1;
  while (argc > nextArgument && argv[nextArgument][0] == '-' && argv[nextArgument][1] != '\0')
  {
    for (const char* flag = argv[nextArgument] + 1; *flag; flag++)
    {
      if (*flag >= '0' && *flag <= '9')
      {
        // like lz4: "-12" means level 12 (levels past 9 compress like 9)
        level = 0;
        while (*flag >= '0' && *flag <= '9')
          level = level * 10 + (*flag++ - '0');
        flag--;
        if (level > 9)
          level = 9;
        continue;
      }
      switch (*flag)
      {
      case 'h':
        showHelp(argv[0]);
        return 0;
      case 'f':
        overwrite = true;
        break;
      default:
        error("unknown flag");
      }
    }
    nextArgument++;
  }

  // input file is the first parameter, STDIN if missing or "-"
  if (argc > nextArgument)
  {
    if (strcmp(argv[nextArgument], "-") != 0)
    {
      inFd = open(argv[nextArgument], O_RDONLY);
      if (inFd < 0)
        error("file not found");
    }
    nextArgument++;
  }

  // output file is the second parameter, STDOUT if missing or "-"
  if (argc > nextArgument && strcmp(argv[nextArgument], "-") != 0)
  {
    outFd = open(argv[nextArgument], O_WRONLY | O_CREAT | O_TRUNC | (overwrite ? 0 : O_EXCL), 0644);
    if (outFd < 0)
      error(errno == EEXIST ? "output file already exists" : "cannot create file");
  }

  compressStream(level);
  if (outFd != 1 && close(outFd) != 0)
    error("cannot write output");
  return 0;
}
