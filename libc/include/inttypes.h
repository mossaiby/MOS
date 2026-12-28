#ifndef _INTTYPES_H
#define _INTTYPES_H
#include <stdint.h>
/* LP64: 64-bit, max and ptr types are long. ILP32 (ARMv7): 64-bit and max are long long,
   ptr types int. */
#if defined(__arm__)
#define __MOS_PRI64 "ll"
#define __MOS_PRIPTR ""
#else
#define __MOS_PRI64 "l"
#define __MOS_PRIPTR "l"
#endif
#define PRId8 "d"
#define PRIdLEAST8 PRId8
#define PRIdFAST8 PRId8
#define PRId16 "d"
#define PRIdLEAST16 PRId16
#define PRIdFAST16 PRId16
#define PRId32 "d"
#define PRIdLEAST32 PRId32
#define PRIdFAST32 PRId32
#define PRId64 __MOS_PRI64 "d"
#define PRIdLEAST64 PRId64
#define PRIdFAST64 PRId64
#define PRIdMAX __MOS_PRI64 "d"
#define PRIdPTR __MOS_PRIPTR "d"
#define PRIi8 "i"
#define PRIiLEAST8 PRIi8
#define PRIiFAST8 PRIi8
#define PRIi16 "i"
#define PRIiLEAST16 PRIi16
#define PRIiFAST16 PRIi16
#define PRIi32 "i"
#define PRIiLEAST32 PRIi32
#define PRIiFAST32 PRIi32
#define PRIi64 __MOS_PRI64 "i"
#define PRIiLEAST64 PRIi64
#define PRIiFAST64 PRIi64
#define PRIiMAX __MOS_PRI64 "i"
#define PRIiPTR __MOS_PRIPTR "i"
#define PRIo8 "o"
#define PRIoLEAST8 PRIo8
#define PRIoFAST8 PRIo8
#define PRIo16 "o"
#define PRIoLEAST16 PRIo16
#define PRIoFAST16 PRIo16
#define PRIo32 "o"
#define PRIoLEAST32 PRIo32
#define PRIoFAST32 PRIo32
#define PRIo64 __MOS_PRI64 "o"
#define PRIoLEAST64 PRIo64
#define PRIoFAST64 PRIo64
#define PRIoMAX __MOS_PRI64 "o"
#define PRIoPTR __MOS_PRIPTR "o"
#define PRIu8 "u"
#define PRIuLEAST8 PRIu8
#define PRIuFAST8 PRIu8
#define PRIu16 "u"
#define PRIuLEAST16 PRIu16
#define PRIuFAST16 PRIu16
#define PRIu32 "u"
#define PRIuLEAST32 PRIu32
#define PRIuFAST32 PRIu32
#define PRIu64 __MOS_PRI64 "u"
#define PRIuLEAST64 PRIu64
#define PRIuFAST64 PRIu64
#define PRIuMAX __MOS_PRI64 "u"
#define PRIuPTR __MOS_PRIPTR "u"
#define PRIx8 "x"
#define PRIxLEAST8 PRIx8
#define PRIxFAST8 PRIx8
#define PRIx16 "x"
#define PRIxLEAST16 PRIx16
#define PRIxFAST16 PRIx16
#define PRIx32 "x"
#define PRIxLEAST32 PRIx32
#define PRIxFAST32 PRIx32
#define PRIx64 __MOS_PRI64 "x"
#define PRIxLEAST64 PRIx64
#define PRIxFAST64 PRIx64
#define PRIxMAX __MOS_PRI64 "x"
#define PRIxPTR __MOS_PRIPTR "x"
#define PRIX8 "X"
#define PRIXLEAST8 PRIX8
#define PRIXFAST8 PRIX8
#define PRIX16 "X"
#define PRIXLEAST16 PRIX16
#define PRIXFAST16 PRIX16
#define PRIX32 "X"
#define PRIXLEAST32 PRIX32
#define PRIXFAST32 PRIX32
#define PRIX64 __MOS_PRI64 "X"
#define PRIXLEAST64 PRIX64
#define PRIXFAST64 PRIX64
#define PRIXMAX __MOS_PRI64 "X"
#define PRIXPTR __MOS_PRIPTR "X"
#define SCNd8 "hhd"
#define SCNdLEAST8 SCNd8
#define SCNdFAST8 SCNd8
#define SCNd16 "hd"
#define SCNdLEAST16 SCNd16
#define SCNdFAST16 SCNd16
#define SCNd32 "d"
#define SCNdLEAST32 SCNd32
#define SCNdFAST32 SCNd32
#define SCNd64 __MOS_PRI64 "d"
#define SCNdLEAST64 SCNd64
#define SCNdFAST64 SCNd64
#define SCNdMAX __MOS_PRI64 "d"
#define SCNdPTR __MOS_PRIPTR "d"
#define SCNi8 "hhi"
#define SCNiLEAST8 SCNi8
#define SCNiFAST8 SCNi8
#define SCNi16 "hi"
#define SCNiLEAST16 SCNi16
#define SCNiFAST16 SCNi16
#define SCNi32 "i"
#define SCNiLEAST32 SCNi32
#define SCNiFAST32 SCNi32
#define SCNi64 __MOS_PRI64 "i"
#define SCNiLEAST64 SCNi64
#define SCNiFAST64 SCNi64
#define SCNiMAX __MOS_PRI64 "i"
#define SCNiPTR __MOS_PRIPTR "i"
#define SCNo8 "hho"
#define SCNoLEAST8 SCNo8
#define SCNoFAST8 SCNo8
#define SCNo16 "ho"
#define SCNoLEAST16 SCNo16
#define SCNoFAST16 SCNo16
#define SCNo32 "o"
#define SCNoLEAST32 SCNo32
#define SCNoFAST32 SCNo32
#define SCNo64 __MOS_PRI64 "o"
#define SCNoLEAST64 SCNo64
#define SCNoFAST64 SCNo64
#define SCNoMAX __MOS_PRI64 "o"
#define SCNoPTR __MOS_PRIPTR "o"
#define SCNu8 "hhu"
#define SCNuLEAST8 SCNu8
#define SCNuFAST8 SCNu8
#define SCNu16 "hu"
#define SCNuLEAST16 SCNu16
#define SCNuFAST16 SCNu16
#define SCNu32 "u"
#define SCNuLEAST32 SCNu32
#define SCNuFAST32 SCNu32
#define SCNu64 __MOS_PRI64 "u"
#define SCNuLEAST64 SCNu64
#define SCNuFAST64 SCNu64
#define SCNuMAX __MOS_PRI64 "u"
#define SCNuPTR __MOS_PRIPTR "u"
#define SCNx8 "hhx"
#define SCNxLEAST8 SCNx8
#define SCNxFAST8 SCNx8
#define SCNx16 "hx"
#define SCNxLEAST16 SCNx16
#define SCNxFAST16 SCNx16
#define SCNx32 "x"
#define SCNxLEAST32 SCNx32
#define SCNxFAST32 SCNx32
#define SCNx64 __MOS_PRI64 "x"
#define SCNxLEAST64 SCNx64
#define SCNxFAST64 SCNx64
#define SCNxMAX __MOS_PRI64 "x"
#define SCNxPTR __MOS_PRIPTR "x"
typedef struct { intmax_t quot, rem; } imaxdiv_t;
intmax_t strtoimax(const char* s, char** end, int base);
uintmax_t strtoumax(const char* s, char** end, int base);
#endif
