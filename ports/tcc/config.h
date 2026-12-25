/* TinyCC configuration for MOS (written by hand; upstream generates it with ./configure).
   The target is chosen on the command line: -DTCC_TARGET_X86_64 or -DTCC_TARGET_ARM64,
   plus -DTARGETOS_MOS for a cross compiler. A compiler built on MOS targets MOS (tcc.h). */
#define TCC_VERSION "0.9.28rc"

#ifdef __MOS__
/* tcc running on MOS: no dlopen, no threads */
# define CONFIG_TCC_STATIC 1
# define CONFIG_TCC_SEMLOCK 0
#endif

/* MOS layout: headers in /usr/include, crt0.o and libraries in /usr/lib,
   tcc's own headers (stdarg.h, tccdefs.h, ...) and libtcc1.a in /usr/lib/tcc */
#ifndef CONFIG_TCCDIR
# define CONFIG_TCCDIR "/usr/lib/tcc"
#endif
#define CONFIG_TCC_SYSINCLUDEPATHS "{B}/include:/usr/include"
#define CONFIG_TCC_LIBPATHS "{B}:/usr/lib"
#define CONFIG_TCC_CRTPREFIX "/usr/lib"
#define CONFIG_TCC_ELFINTERP "-"
