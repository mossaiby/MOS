/* -------------------------------------------------------------- */
/*
 *  TCC - Tiny C Compiler
 *
 *  tcctools.c - extra tools and and -m32/64 support
 *
 */

/* -------------------------------------------------------------- */
/*
 * This program is for making libtcc1.a without ar
 * tiny_libmaker - tiny elf lib maker
 * usage: tiny_libmaker [lib] files...
 * Copyright (c) 2007 Timppa
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA.
 */

#include "tcc.h"
#include <sys/stat.h>

//#define ARMAG  "!<arch>\n"
#define ARFMAG "`\n"

typedef struct {
    char ar_name[16];
    char ar_date[12];
    char ar_uid[6];
    char ar_gid[6];
    char ar_mode[8];
    char ar_size[10];
    char ar_fmag[2];
} ArHdr;

static unsigned long le2belong(unsigned long ul) {
    return ((ul & 0xFF0000)>>8)+((ul & 0xFF000000)>>24) +
        ((ul & 0xFF)<<24)+((ul & 0xFF00)<<8);
}

/* MOS: a member's name from its header field p (trailing blanks already cut). Names over 15
   characters are kept in the GNU "//" member, lt (ltsize bytes), and the header holds "/N",
   their offset in it; each ends with "/\n" there. Other names end with '/'. */
#define AR_NAMEMAX 256
static void ar_name(const char *p, const char *lt, int ltsize, char *out)
{
    int n = 0;
    if (p[0] == '/' && p[1] >= '0' && p[1] <= '9' && lt) {
        int off = atoi(p + 1);
        while (off >= 0 && off + n < ltsize && n < AR_NAMEMAX - 1 &&
               lt[off + n] != '/' && lt[off + n] != '\n') {
            out[n] = lt[off + n];
            n++;
        }
    } else {
        while (p[n] && n < AR_NAMEMAX - 1) {
            out[n] = p[n];
            n++;
        }
        if (n > 1 && out[n - 1] == '/')
            n--;
    }
    out[n] = 0;
}

static int ar_usage(int ret) {
    fprintf(stderr, "usage: tcc -ar [crstvx] lib [files]\n");
    fprintf(stderr, "create library ([abdiopN] not supported).\n");
    return ret;
}

ST_FUNC int tcc_tool_ar(int argc, char **argv)
{
    static const ArHdr arhdr_init = {
        "/               ",
        "0           ",
        "0     ",
        "0     ",
        "0       ",
        "0         ",
        ARFMAG
        };

    ArHdr arhdr = arhdr_init;
    ArHdr arhdro = arhdr_init;

    FILE *fi, *fh = NULL, *fo = NULL;
    ElfW(Ehdr) *ehdr;
    ElfW(Shdr) *shdr;
    ElfW(Sym) *sym;
    int i, fsize, i_lib, i_obj;
    char *buf, *shstr, *symtab, *strtab;
    int symtabsize = 0;//, strtabsize = 0;
    char *anames = NULL;
    int *afpos = NULL;
    int istrlen, strpos = 0, fpos = 0, funccnt = 0, funcmax, hofs;
    char tfile[260], stmp[20];
    char *file, *name;
    int ret = 2;
    const char *ops_conflict = "habdiopN";  // unsupported but destructive if ignored.
    int extract = 0;
    int table = 0;
    int verbose = 0;
    int keep = 0;     /* MOS: r or q, keep the members not named */
    char *lt = NULL;  /* MOS: the archive's long-name table, ltsize bytes */
    int ltsize = 0;
    char aname[AR_NAMEMAX];

    i_lib = 0; i_obj = 0;  // will hold the index of the lib and first obj
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (*a == '-' && strchr(a, '.'))
            ret = 1; // -x.y is always invalid (same as gnu ar)
        if ((*a == '-') || (i == 1 && !strchr(a, '.'))) {  // options argument
            if (strpbrk(a, ops_conflict))
                ret = 1;
            if (strchr(a, 'x'))
                extract = 1;
            if (strchr(a, 'r') || strchr(a, 'q'))
                keep = 1;
            if (strchr(a, 't'))
                table = 1;
            if (strchr(a, 'v'))
                verbose = 1;
        } else {  // lib or obj files: don't abort - keep validating all args.
            if (!i_lib)  // first file is the lib
                i_lib = i;
            else if (!i_obj)  // second file is the first obj
                i_obj = i;
        }
    }

    if (!i_lib)  // i_obj implies also i_lib.
        ret = 1;
    i_obj = i_obj ? i_obj : argc;  // An empty archive will be generated if no input file is given

    if (ret == 1)
        return ar_usage(ret);

    if (extract || table) {
        if ((fh = fopen(argv[i_lib], "rb")) == NULL)
        {
            fprintf(stderr, "tcc: ar: can't open file %s\n", argv[i_lib]);
            goto finish;
        }
        fread(stmp, 1, 8, fh);
	if (memcmp(stmp,ARMAG,8))
	{
no_ar:
            fprintf(stderr, "tcc: ar: not an ar archive %s\n", argv[i_lib]);
            goto finish;
	}
	while (fread(&arhdr, 1, sizeof(arhdr), fh) == sizeof(arhdr)) {
	    char *p, *e;

	    if (memcmp(arhdr.ar_fmag, ARFMAG, 2))
		goto no_ar;
	    p = arhdr.ar_name;
	    for (e = p + sizeof arhdr.ar_name; e > p && e[-1] == ' ';)
		e--;
	    *e = '\0';
	    arhdr.ar_size[sizeof arhdr.ar_size-1] = 0;
	    fsize = atoi(arhdr.ar_size);
	    buf = tcc_malloc(fsize + 1);
	    fread(buf, fsize, 1, fh);
	    if (fsize & 1)
		fgetc(fh);
	    if (!strcmp(p, "//")) {        /* MOS: the long-name table */
		tcc_free(lt);
		lt = buf;
		ltsize = fsize;
		continue;
	    }
	    if (strcmp(p, "/") && strcmp(p, "/SYM64/")) {
		ar_name(p, lt, ltsize, aname);
		/* tv not implemented */
	        if (table || verbose)
		    printf("%s%s\n", extract ? "x - " : "", aname);
		if (extract) {
		    if ((fo = fopen(aname, "wb")) == NULL)
		    {
			fprintf(stderr, "tcc: ar: can't create file %s\n", aname);
		        tcc_free(buf);
			goto finish;
		    }
		    fwrite(buf, fsize, 1, fo);
		    fclose(fo);
		    /* ignore date/uid/gid/mode */
		}
	    }
            tcc_free(buf);
	}
	ret = 0;
finish:
	if (fh)
		fclose(fh);
	tcc_free(lt);
	return ret;
    }

    /* MOS: the archive is put together in memory. With r (or q) the members named on the
       command line replace members of the same name or are added, and the others are kept,
       as with other ar programs; without it the archive holds just the files named. Each
       member records its file's modification time, which make uses for lib.a(member.o). */
    {
        typedef struct { char name[AR_NAMEMAX]; long date; char* buf; int size; int lofs; } ArMem;
        ArMem* mem = NULL;
        int nmem = 0, m;
        char *ltab = NULL;     /* the long-name table written, ltlen bytes */
        int ltlen = 0;

        funcmax = 250;
        afpos = tcc_realloc(NULL, funcmax * sizeof *afpos); // 250 func

        if (keep && (fh = fopen(argv[i_lib], "rb")) != NULL) {
            if (fread(stmp, 1, 8, fh) == 8 && !memcmp(stmp, ARMAG, 8)) {
                while (fread(&arhdr, 1, sizeof(arhdr), fh) == sizeof(arhdr)) {
                    char *p = arhdr.ar_name, *e;
                    long date;
                    if (memcmp(arhdr.ar_fmag, ARFMAG, 2))
                        break;
                    arhdr.ar_uid[0] = 0;   /* ends ar_date */
                    date = atol(arhdr.ar_date);
                    arhdr.ar_date[0] = 0;  /* ends a full-length ar_name */
                    for (e = p + sizeof arhdr.ar_name; e > p && e[-1] == ' ';)
                        e--;
                    *e = '\0';
                    arhdr.ar_size[sizeof arhdr.ar_size-1] = 0;
                    fsize = atoi(arhdr.ar_size);
                    buf = tcc_malloc(fsize + 1);
                    if (fread(buf, 1, fsize, fh) != (size_t)fsize) {
                        tcc_free(buf);
                        break;
                    }
                    if (fsize & 1)
                        fgetc(fh);
                    if (!strcmp(p, "//")) {
                        tcc_free(lt);
                        lt = buf;
                        ltsize = fsize;
                        continue;
                    }
                    if (!strcmp(p, "/") || !strcmp(p, "/SYM64/")) {
                        tcc_free(buf);
                        continue;
                    }
                    mem = tcc_realloc(mem, (nmem + 1) * sizeof *mem);
                    ar_name(p, lt, ltsize, mem[nmem].name);
                    mem[nmem].date = date;
                    mem[nmem].buf = buf;
                    mem[nmem].size = fsize;
                    nmem++;
                }
            }
            fclose(fh);
            fh = NULL;
        }

        // i_obj = first input object file
        for (; i_obj < argc; i_obj++) {
            struct stat st;
            char mname[AR_NAMEMAX];
            if (*argv[i_obj] == '-')  // by now, all options start with '-'
                continue;
            if ((fi = fopen(argv[i_obj], "rb")) == NULL) {
                fprintf(stderr, "tcc: ar: can't open file %s \n", argv[i_obj]);
                goto mem_end;
            }
            if (verbose)
                printf("%s - %s\n", keep ? "r" : "a", argv[i_obj]);
            fseek(fi, 0, SEEK_END);
            fsize = ftell(fi);
            fseek(fi, 0, SEEK_SET);
            buf = tcc_malloc(fsize + 1);
            fread(buf, fsize, 1, fi);
            fclose(fi);
            ehdr = (ElfW(Ehdr) *)buf;
            if (fsize < (int)sizeof *ehdr || ehdr->e_ident[4] != ELFCLASSW) {
                fprintf(stderr, "tcc: ar: Unsupported Elf Class: %s\n", argv[i_obj]);
                tcc_free(buf);
                goto mem_end;
            }
            file = argv[i_obj];
            for (name = strchr(file, 0);
                 name > file && name[-1] != '/' && name[-1] != '\\';
                 --name);
            istrlen = strlen(name);
            if (istrlen > AR_NAMEMAX - 1)
                istrlen = AR_NAMEMAX - 1;
            memcpy(mname, name, istrlen);
            mname[istrlen] = 0;
            /* an archive from an older ar holds the name cut to 15 characters */
            for (m = 0; m < nmem && strcmp(mem[m].name, mname) &&
                        !(istrlen > 15 && strlen(mem[m].name) == 15 &&
                          !strncmp(mem[m].name, mname, 15)); m++)
                ;
            if (m < nmem)
                strcpy(mem[m].name, mname);
            if (m == nmem) {
                mem = tcc_realloc(mem, (nmem + 1) * sizeof *mem);
                strcpy(mem[nmem++].name, mname);
            } else {
                tcc_free(mem[m].buf);
            }
            mem[m].buf = buf;
            mem[m].size = fsize;
            mem[m].date = stat(argv[i_obj], &st) == 0 ? (long)st.st_mtime : 0;
        }

        // the GNU long-name table: names that do not fit the 16 bytes with their '/'
        for (m = 0; m < nmem; m++) {
            int len = strlen(mem[m].name);
            mem[m].lofs = -1;
            if (len > 15) {
                ltab = tcc_realloc(ltab, ltlen + len + 2);
                mem[m].lofs = ltlen;
                memcpy(ltab + ltlen, mem[m].name, len);
                memcpy(ltab + ltlen + len, "/\n", 2);
                ltlen += len + 2;
            }
        }

        // the symbol index: global symbols defined by each member
        for (m = 0; m < nmem; m++) {
            buf = mem[m].buf;
            ehdr = (ElfW(Ehdr) *)buf;
            symtab = strtab = NULL;
            if (mem[m].size >= (int)sizeof *ehdr && !memcmp(buf, ELFMAG, 4) &&
                ehdr->e_ident[4] == ELFCLASSW) {
                shdr = (ElfW(Shdr) *) (buf + ehdr->e_shoff + ehdr->e_shstrndx * ehdr->e_shentsize);
                shstr = (char *)(buf + shdr->sh_offset);
                for (i = 0; i < ehdr->e_shnum; i++) {
                    shdr = (ElfW(Shdr) *) (buf + ehdr->e_shoff + i * ehdr->e_shentsize);
                    if (!shdr->sh_offset)
                        continue;
                    if (shdr->sh_type == SHT_SYMTAB) {
                        symtab = (char *)(buf + shdr->sh_offset);
                        symtabsize = shdr->sh_size;
                    }
                    if (shdr->sh_type == SHT_STRTAB && !strcmp(shstr + shdr->sh_name, ".strtab"))
                        strtab = (char *)(buf + shdr->sh_offset);
                }
            }
            if (symtab && strtab) {
                int nsym = symtabsize / sizeof(ElfW(Sym));
                for (i = 1; i < nsym; i++) {
                    sym = (ElfW(Sym) *) (symtab + i * sizeof(ElfW(Sym)));
                    if (sym->st_shndx &&
                        (sym->st_info == 0x10
                        || sym->st_info == 0x11
                        || sym->st_info == 0x12
                        || sym->st_info == 0x20
                        || sym->st_info == 0x21
                        || sym->st_info == 0x22
                        )) {
                        istrlen = strlen(strtab + sym->st_name)+1;
                        anames = tcc_realloc(anames, strpos+istrlen);
                        strcpy(anames + strpos, strtab + sym->st_name);
                        strpos += istrlen;
                        if (++funccnt >= funcmax) {
                            funcmax += 250;
                            afpos = tcc_realloc(afpos, funcmax * sizeof *afpos); // 250 func more
                        }
                        afpos[funccnt] = fpos;
                    }
                }
            }
            fpos += mem[m].size + sizeof(arhdro);
            if (fpos & 1)
                ++fpos;
        }

        sprintf(tfile, "%s.tmp", argv[i_lib]);
        if ((fh = fopen(tfile, "wb")) == NULL) {
            fprintf(stderr, "tcc: ar: can't create file %s\n", tfile);
            goto mem_end;
        }
        fwrite(ARMAG, 8, 1, fh);
        if (funccnt) {
            int pad;
            hofs = 8 + sizeof(arhdr) + strpos + (funccnt+1) * sizeof(int);
            pad = hofs & 1;
            hofs += pad;
            if (ltlen)
                hofs += sizeof(arhdr) + ltlen + (ltlen & 1);
            sprintf(stmp, "%-10d", (int)(strpos + (funccnt+1) * sizeof(int)) + pad);
            memcpy(&arhdr, &arhdr_init, sizeof arhdr);
            memcpy(&arhdr.ar_size, stmp, 10);
            fwrite(&arhdr, sizeof(arhdr), 1, fh);
            afpos[0] = le2belong(funccnt);
            for (i=1; i<=funccnt; i++)
                afpos[i] = le2belong(afpos[i] + hofs);
            fwrite(afpos, (funccnt+1) * sizeof(int), 1, fh);
            fwrite(anames, strpos, 1, fh);
            if (pad)
                fwrite("", 1, 1, fh);
        }
        if (ltlen) {
            memset(&arhdr, ' ', sizeof arhdr);
            memcpy(arhdr.ar_name, "//", 2);
            sprintf(stmp, "%-10d", ltlen);
            memcpy(&arhdr.ar_size, stmp, 10);
            memcpy(arhdr.ar_fmag, ARFMAG, 2);
            fwrite(&arhdr, sizeof(arhdr), 1, fh);
            fwrite(ltab, ltlen, 1, fh);
            if (ltlen & 1)
                fputc('\n', fh);
        }
        memcpy(&arhdro.ar_mode, "100644", 6);
        for (m = 0; m < nmem; m++) {
            char date[16];
            memset(arhdro.ar_name, ' ', sizeof(arhdro.ar_name));
            if (mem[m].lofs >= 0) {
                sprintf(stmp, "/%d", mem[m].lofs);
                memcpy(arhdro.ar_name, stmp, strlen(stmp));
            } else {
                istrlen = strlen(mem[m].name);
                memcpy(arhdro.ar_name, mem[m].name, istrlen);
                arhdro.ar_name[istrlen] = '/';
            }
            sprintf(date, "%-12ld", mem[m].date);
            memcpy(arhdro.ar_date, date, 12);
            sprintf(stmp, "%-10d", mem[m].size);
            memcpy(&arhdro.ar_size, stmp, 10);
            fwrite(&arhdro, sizeof(arhdro), 1, fh);
            fwrite(mem[m].buf, mem[m].size, 1, fh);
            if (mem[m].size & 1)
                fputc(0, fh);
        }
        if (fclose(fh) == 0) {
            fh = NULL;
            remove(argv[i_lib]);
            if (rename(tfile, argv[i_lib]) == 0)
                ret = 0;
            else
                fprintf(stderr, "tcc: ar: can't create file %s\n", argv[i_lib]);
        }
        if (fh) {
            fclose(fh);
            fh = NULL;
        }
        if (ret)
            remove(tfile);
    mem_end:
        for (m = 0; m < nmem; m++)
            tcc_free(mem[m].buf);
        tcc_free(mem);
        tcc_free(ltab);
    }
    tcc_free(lt);
    if (anames)
        tcc_free(anames);
    if (afpos)
        tcc_free(afpos);
    return ret;
}

/* -------------------------------------------------------------- */
/*
 * tiny_impdef creates an export definition file (.def) from a dll
 * on MS-Windows. Usage: tiny_impdef library.dll [-o outputfile]"
 *
 *  Copyright (c) 2005,2007 grischka
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
 */

#ifdef TCC_TARGET_PE

ST_FUNC int tcc_tool_impdef(int argc, char **argv)
{
    int ret, v, i;
    char infile[260];
    char outfile[260];

    const char *file;
    char *p, *q;
    FILE *fp, *op;

#ifdef _WIN32
    char path[260];
#endif

    infile[0] = outfile[0] = 0;
    fp = op = NULL;
    ret = 1;
    p = NULL;
    v = 0;

    for (i = 1; i < argc; ++i) {
        const char *a = argv[i];
        if ('-' == a[0]) {
            if (0 == strcmp(a, "-v")) {
                v = 1;
            } else if (0 == strcmp(a, "-o")) {
                if (++i == argc)
                    goto usage;
                strcpy(outfile, argv[i]);
            } else
                goto usage;
        } else if (0 == infile[0])
            strcpy(infile, a);
        else
            goto usage;
    }

    if (0 == infile[0]) {
usage:
        fprintf(stderr,
            "usage: tcc -impdef library.dll [-v] [-o outputfile]\n"
            "create export definition file (.def) from dll\n"
            );
        goto the_end;
    }

    if (0 == outfile[0]) {
        strcpy(outfile, tcc_basename(infile));
        q = strrchr(outfile, '.');
        if (NULL == q)
            q = strchr(outfile, 0);
        strcpy(q, ".def");
    }

    file = infile;
#ifdef _WIN32
    if (SearchPath(NULL, file, ".dll", sizeof path, path, NULL))
        file = path;
#endif
    ret = tcc_get_dllexports(file, &p);
    if (ret || !p) {
        fprintf(stderr, "tcc: impdef: %s '%s'\n",
            ret == -1 ? "can't find file" :
            ret ==  1 ? "can't read symbols" :
            ret ==  0 ? "no symbols found in" :
            "unknown file type", file);
        ret = 1;
        goto the_end;
    }

    if (v)
        printf("-> %s\n", file);

    op = fopen(outfile, "wb");
    if (NULL == op) {
        fprintf(stderr, "tcc: impdef: could not create output file: %s\n", outfile);
        goto the_end;
    }

    fprintf(op, "LIBRARY %s\n\nEXPORTS\n", tcc_basename(file));
    for (q = p, i = 0; *q; ++i) {
        fprintf(op, "%s\n", q);
        q += strlen(q) + 1;
    }

    if (v)
        printf("<- %s (%d symbol%s)\n", outfile, i, &"s"[i<2]);

    ret = 0;

the_end:
    if (p)
        tcc_free(p);
    if (fp)
        fclose(fp);
    if (op)
        fclose(op);
    return ret;
}

#endif /* TCC_TARGET_PE */

/* -------------------------------------------------------------- */
/*
 *  TCC - Tiny C Compiler
 *
 *  Copyright (c) 2001-2004 Fabrice Bellard
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

/* re-execute the i386/x86_64 cross-compilers with tcc -m32/-m64: */

#if !defined TCC_TARGET_I386 && !defined TCC_TARGET_X86_64

ST_FUNC int tcc_tool_cross(char **argv, int option)
{
    fprintf(stderr, "tcc -m%d not implemented\n", option);
    return 1;
}

#else
#ifdef _WIN32
#include <process.h>

/* - Empty argument or with space/tab (not newline) requires quoting.
 * - Double-quotes at the value require '\'-escape, regardless of quoting.
 * - Consecutive (or 1) backslashes at the value all need '\'-escape only if
 *   followed by [escaped] double quote, else taken literally, e.g. <x\\y\>
 *   remains literal without quoting or esc, but <x\\"y\> becomes <x\\\\\"y\>.
 * - This "before double quote" rule applies also before delimiting quoting,
 *   e.g. <x\y \"z\> becomes <"x\y \\\"z\\"> (quoting required because space).
 *
 * https://learn.microsoft.com/en-us/cpp/c-language/parsing-c-command-line-arguments
 */
static char *quote_win32(const char *s)
{
    char *o, *r = tcc_malloc(2 * strlen(s) + 3);   /* max-esc, quotes, \0 */
    int cbs = 0, quoted = !*s;  /* consecutive backslashes before current */

    for (o = r; *s; *o++ = *s++) {
        quoted |= *s == ' ' || *s == '\t';
        if (*s == '\\' || *s == '"')
            *o++ = '\\';
        else
            o -= cbs;  /* undo cbs escapes, if any (not followed by DQ) */
        cbs = *s == '\\' ? cbs + 1 : 0;
    }
    if (quoted) {
        memmove(r + 1, r, o++ - r);
        *r = *o++ = '"';
    } else {
        o -= cbs;
    }

    *o = 0;
    return r; /* don't bother with realloc(r, o-r+1) */
}

static int execvp_win32(const char *prog, char **argv)
{
    int ret; char **p;
    /* replace all " by \" */
    for (p = argv; *p; ++p)
        *p = quote_win32(*p);
    ret = _spawnvp(P_NOWAIT, prog, (const char *const*)argv);
    if (-1 == ret)
        return ret;
    _cwait(&ret, ret, WAIT_CHILD);
    exit(ret);
}
#define execvp execvp_win32
#endif /* _WIN32 */

ST_FUNC int tcc_tool_cross(char **argv, int target)
{
    char program[4096];
    char *a0 = argv[0];
    int prefix = tcc_basename(a0) - a0;

    snprintf(program, sizeof program,
        "%.*s%s"
#ifdef TCC_TARGET_PE
        "-win32"
#endif
        "-tcc"
#ifdef _WIN32
        ".exe"
#endif
        , prefix, a0, target == 64 ? "x86_64" : "i386");

    if (strcmp(a0, program))
        execvp(argv[0] = program, argv);
    fprintf(stderr, "tcc: could not run '%s'\n", program);
    return 1;
}

#endif /* TCC_TARGET_I386 && TCC_TARGET_X86_64 */
/* -------------------------------------------------------------- */
/* enable commandline wildcard expansion (tcc -o x.exe *.c) */

#ifdef _WIN32
const int _CRT_glob = 1;
#ifndef _CRT_glob
const int _dowildcard = 1;
#endif
#endif

/* -------------------------------------------------------------- */
/* generate xxx.d file */

static char *escape_target_dep(const char *s) {
    char *res = tcc_malloc(strlen(s) * 2 + 1);
    int j;
    for (j = 0; *s; s++, j++) {
        if (is_space(*s)) {
            res[j++] = '\\';
        }
        res[j] = *s;
    }
    res[j] = '\0';
    return res;
}

ST_FUNC int gen_makedeps(TCCState *s1, const char *target, const char *filename)
{
    FILE *depout;
    char buf[1024];
    char **escaped_targets;
    int i, k, num_targets;

    if (!filename) {
        /* compute filename automatically: dir/file.o -> dir/file.d */
        snprintf(buf, sizeof buf, "%.*s.d",
            (int)(tcc_fileextension(target) - target), target);
        filename = buf;
    }

    if(!strcmp(filename, "-"))
        depout = fdopen(1, "w");
    else
        /* XXX return err codes instead of error() ? */
        depout = fopen(filename, "w");
    if (!depout)
        return tcc_error_noabort("could not open '%s'", filename);
    if (s1->verbose)
        printf("<- %s\n", filename);

    escaped_targets = tcc_malloc(s1->nb_target_deps * sizeof(*escaped_targets));
    num_targets = 0;
    for (i = 0; i<s1->nb_target_deps; ++i) {
        for (k = 0; k < i; ++k)
            if (0 == strcmp(s1->target_deps[i], s1->target_deps[k]))
                goto next;
        escaped_targets[num_targets++] = escape_target_dep(s1->target_deps[i]);
    next:;
    }

    fprintf(depout, "%s:", target);
    for (i = 0; i < num_targets; ++i)
        fprintf(depout, " \\\n  %s", escaped_targets[i]);
    fprintf(depout, "\n");
    if (s1->gen_phony_deps) {
        /* Skip first file, which is the c file.
         * Only works for single file give on command-line,
         * but other compilers have the same limitation */
        for (i = 1; i < num_targets; ++i)
            fprintf(depout, "%s:\n", escaped_targets[i]);
    }
    for (i = 0; i < num_targets; ++i)
        tcc_free(escaped_targets[i]);
    tcc_free(escaped_targets);
    fclose(depout);
    return 0;
}

/* -------------------------------------------------------------- */
