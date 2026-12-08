/*
 * lsptres - list partition.resource
 *
 * Dumps the partitions published by ptable.library scanner
 * (RDB, MBR, GPT and superfloppy "flat" layouts), whether
 * cold-registered at boot or hot-mounted at runtime.
 *
 */

/* Version string macros (VERSION/DATE injected by the Makefile via -D) */
#define STR_HELPER(x) #x
#define STR(x) STR_HELPER(x)
#define MAKE_VERSION_STRING(toolname) \
    "$VER: " toolname " " STR(VERSION) " (" STR(DATE) ")"

const char version[] = MAKE_VERSION_STRING("lsptres");

#include <exec/types.h>
#include <exec/nodes.h>
#include <exec/lists.h>
#include <exec/semaphores.h>

#include <dos/rdargs.h>
#include <proto/exec.h>
#include <proto/dos.h>

#include <stdio.h>

#include "page.h"

#define PART_RESOURCE_NAME "partition.resource"

/* pe_Source values (ptable_pub.i) */
#define PES_MBR  0
#define PES_GPT  1
#define PES_RDB  2
#define PES_FLAT 3
#define PES_OPTICAL 4

/* pe_ReadMode values (ptable_pub.i PERM_*) */
#define PERM_NSCMD 1
#define PERM_TD64  2
#define PERM_SCSI  3
#define PERM_CMD   4

/* pe_Flags masks (ptable_pub.i defines bit NUMBERS; these are masks) */
#define PEF_PRESENT  (1<<0)
#define PEF_BOOTABLE (1<<1)
#define PEF_NOMOUNT  (1<<2)
#define PEF_MOUNTED  (1<<3)
#define PEF_INVALID  (1<<4)
#define PEF_KEEPSTATIC (1<<5)  /* layout 4: static mount kept on removal */

/* partition.resource layout: MUST mirror ptable_pub.i, append-only,
 * new fields are only ever added at the end (never inserted), guarded by
 * pr_Layout / pe_Length. Keep this block in lockstep with ptable_pub.i. */
struct PartResource {
    struct Node            pr_Node;       /*  0..13 */
    UBYTE                  pr_libpad[20]; /* 14..33  LIB_Flags..LIB_OpenCnt */
    struct List            pr_PartList;   /* 34 */
    struct SignalSemaphore pr_Lock;       /* 48 (46 bytes) */
    UWORD                  pr_Layout;     /* 94  layout version (PTR_LAYOUT_V) */
    UWORD                  pr_EntrySize;  /* 96  publisher's pe_Sizeof */
};                                        /* 98 */

#define PTR_LAYOUT_KNOWN 6  /* highest layout this tool understands */

/* PartEntry (ptable_pub.i; layout = PTR_LAYOUT_KNOWN) */
struct PartEntry {
    struct Node  pe_Node;        /*  0  (ln_Name -> pe_NameB) */
    char        *pe_Device;      /* 14 */
    ULONG        pe_Unit;        /* 18 */
    ULONG        pe_PartIndex;   /* 22 */
    UBYTE        pe_Source;      /* 26 */
    UBYTE        pe_Flags;       /* 27 */
    LONG         pe_BootPri;     /* 28 */
    ULONG        pe_StartLBA;    /* 32 */
    ULONG        pe_BlockCount;  /* 36 */
    ULONG        pe_DosType;     /* 40 */
    APTR         pe_DevNode;     /* 44 */
    APTR         pe_BlobPtr;     /* 48 */
    ULONG        pe_BlobSize;    /* 52 */
    UBYTE        pe_NameB[32];   /* 56  (BSTR) */
    ULONG        pe_Envec[21];   /* 88 */
    UBYTE        pe_ReadMode;    /* 172 */
    UBYTE        pe_BlockShift;  /* 173 layout 6: log2 bytes per block, 0 = 512 */
    UBYTE        pe_MountName[32];/* 174 (BSTR) */
    UBYTE        pe_pad2[2];     /* 206 (pad to pe_MountFlags) */
    ULONG        pe_MountFlags;  /* 208 */
    UBYTE        pe_Control[32]; /* 212 (BSTR) */
    UWORD        pe_Length;      /* 244 allocated entry size (bounds-check
                                  *     appended fields against this) */
    UBYTE        pe_pad3[2];     /* 246 (pad to pe_NodeDosType) */
    ULONG        pe_NodeDosType; /* 248 layout 3: DosType stamped on the node */
    UBYTE        pe_FsName[8];   /* 252 layout 6: filesystem from the registrant,
                                  *     NUL-padded, no NUL when 8 long */
};                               /* 260 */

static const char *src_name(UBYTE s)
{
    switch (s) {
    case PES_MBR:  return "MBR";
    case PES_GPT:  return "GPT";
    case PES_RDB:  return "RDB";
    case PES_FLAT: return "FLT";
    case PES_OPTICAL: return "OPT";
    }
    return "?? ";
}

static void print_dostype(ULONG dt)
{
    int i;
    for (i = 24; i >= 0; i -= 8) {
        UBYTE c = (UBYTE)(dt >> i);
        pout("%c", (c >= 0x20 && c < 0x7f) ? c : '.');
    }
}

static const char *cmd_name(UBYTE m)
{
    switch (m) {
    case PERM_NSCMD: return "NSCMD";
    case PERM_TD64:  return "TD64";
    case PERM_SCSI:  return "SCSI";
    case PERM_CMD:   return "CMD";
    }
    return "?";
}

/* pe_Control BSTR -> C string (empty when no CONTROL resolved); a statically
   mounted node may carry its mountlist CONTROL with surrounding quotes, so
   strip one matched leading+trailing pair for display. */
static const char *ctrl_str(const struct PartEntry *pe)
{
    static char s[33];
    int len = pe->pe_Control[0], i, off = 0;
    if (len > 31)
        len = 31;
    if (len >= 2 && pe->pe_Control[1] == '"' && pe->pe_Control[len] == '"') {
        off = 1;
        len -= 2;
    }
    for (i = 0; i < len; i++)
        s[i] = pe->pe_Control[1 + off + i];
    s[i] = '\0';
    return s;
}

/* publisher layout is 4 or newer: PEF_KEEPSTATIC is meaningful */
static int g_layout4;
/* publisher layout is 6 or newer: pe_BlockShift and pe_FsName are meaningful */
static int g_layout6;

/* Filesystem the handler reported for its partition, empty when unknown */
static const char *fs_str(const struct PartEntry *pe)
{
    static char s[9];
    int i;

    s[0] = '\0';
    if (!g_layout6)
        return s;
    for (i = 0; i < 8 && pe->pe_FsName[i] >= ' ' && pe->pe_FsName[i] < 127; i++)
        s[i] = pe->pe_FsName[i];
    s[i] = '\0';
    return s;
}

/* 5-char flag picture. First char is three-valued: P present, I invalid
   (a card is in but it has no partition for this mounted slot), - absent.
   The fifth char marks a mount running on a node the library did not
   build (pe_BlobPtr = 0): a hand-mounted DOSDriver that claimed the
   partition, or one adopted by the mount-time name reuse. S = the
   PEF_KEEPSTATIC policy bit says the mount survives a card removal,
   s = it follows the normal UNMOUNT policy. A pre-v4 publisher does not
   stamp the bit, so a plain S (ownership only) is shown there. */
static const char *flags_str(const struct PartEntry *pe)
{
    static char s[6];
    UBYTE f = pe->pe_Flags;
    s[0] = (f & PEF_PRESENT) ? 'P' : (f & PEF_INVALID) ? 'I' : '-';
    s[1] = (f & PEF_BOOTABLE) ? 'B' : '-';
    s[2] = (f & PEF_NOMOUNT)  ? 'N' : '-';
    s[3] = (f & PEF_MOUNTED)  ? 'M' : '-';
    s[4] = ((f & PEF_MOUNTED) && !pe->pe_BlobPtr)
           ? (!g_layout4 ? 'S' : (f & PEF_KEEPSTATIC) ? 'S' : 's') : '-';
    s[5] = '\0';
    return s;
}

/* merged Name column: the partition name, plus ">dosname" when the partition
   is mounted under a different DOS name (e.g. "MFMb0>MS"). Mount state itself
   is read from the M flag, shown on every row. */
static const char *merged_name(const struct PartEntry *pe)
{
    static char s[65];    /* 31 name + '>' + 31 mount name + NUL */
    const UBYTE *b = pe->pe_NameB;
    const UBYTE *m = NULL;
    int n = 0, i, len, ml, same;

    len = b[0];
    if (len > 31)
        len = 31;
    for (i = 0; i < len; i++)
        s[n++] = b[1 + i];

    if (pe->pe_MountName[0])
        m = pe->pe_MountName;
    else if (pe->pe_Flags & PEF_MOUNTED)
        m = pe->pe_NameB;

    if (m) {
        ml = m[0];
        if (ml > 31)
            ml = 31;
        same = (ml == len);
        for (i = 0; same && i < len; i++)
            if (m[1 + i] != b[1 + i])
                same = 0;
        if (!same) {
            s[n++] = '>';
            for (i = 0; i < ml; i++)
                s[n++] = m[1 + i];
        }
    }
    s[n] = '\0';
    return s;
}

/* A stable copy of one entry: printf cannot run under Forbid (DOS I/O
 * waits), so rows are printed from a snapshot. pe_Device points into
 * entry-owned memory, so the string is copied alongside. */
#define SNAP_MAX 64
struct Snap {
    struct PartEntry pe;
    char             dev[16];  /* the Device column prints at most 13 chars */
};

/* Copy up to SNAP_MAX entries under Forbid; returns the total list count
 * (which may exceed the number copied). */
static int snap_entries(struct List *list, struct Snap *sn)
{
    struct Node *n;
    int total = 0, i, c;
    const char *d;

    Forbid();
    for (n = list->lh_Head; n->ln_Succ; n = n->ln_Succ, total++) {
        if (total >= SNAP_MAX)
            continue;
        sn[total].pe = *(struct PartEntry *)n;
        sn[total].dev[0] = '\0';
        d = ((struct PartEntry *)n)->pe_Device;
        if (d) {
            c = 0;
            for (i = 0; d[i] && i < 15; i++)
                c = i + 1;
            for (i = 0; i < c; i++)
                sn[total].dev[i] = d[i];
            sn[total].dev[c] = '\0';
        }
        sn[total].pe.pe_Device = sn[total].dev;
    }
    Permit();
    return total;
}

/* Default columns plus, when verbose, Start/Blocks/Size */
static void view_all(struct Snap *sn, int count, int verbose, int nodedt)
{
    struct PartEntry *pe;
    int row;

    pout("%-12s %-13s %4s %4s %-3s %3s %-10s %-4s %-5s %5s %-10s",
           "Name", "Device", "Unit", "Part", "Src", "Pri",
           "DosType", "Text", "Flags", "MFlg", "Ctrl");
    if (verbose)
        pout(" %-5s %10s %11s %6s %-8s", "CMD", "Start", "Blocks", "Size", "FS");
    pout("\n");

    pout("%-12s %-13s %4s %4s %-3s %3s %-10s %-4s %-5s %5s %-10s",
           "------------", "-------------", "----", "----", "---", "---",
           "----------", "----", "-----", "-----", "----------");
    if (verbose)
        pout(" %-5s %10s %11s %6s %-8s", "-----", "----------", "-----------", "------",
             "--------");
    pout("\n");

    for (row = 0; row < count; row++) {
        ULONG dt;

        pe = &sn[row].pe;
        /* The DosType the mount really uses. pe_DosType is only what was
         * DETECTED on the card; once mounted, what matters is the DosType the
         * node carries, which is the auto-detect marker for a handler finding
         * its own partition and whatever the consumer asked for otherwise. An
         * unmounted entry has no node, so it falls back to the detected value. */
        dt = pe->pe_DosType;
        if (nodedt && pe->pe_NodeDosType && (pe->pe_Flags & PEF_MOUNTED))
            dt = pe->pe_NodeDosType;
        pout("%-12s %-13.13s %4lu %4lu %-3s %3ld 0x%08lX ",
               merged_name(pe),
               pe->pe_Device ? pe->pe_Device : (char *)"?",
               (unsigned long)pe->pe_Unit,
               (unsigned long)pe->pe_PartIndex,
               src_name(pe->pe_Source),
               (long)pe->pe_BootPri,
               (unsigned long)dt);
        print_dostype(dt);
        pout(" %-5s %5lu %-10s",
               flags_str(pe),
               (unsigned long)pe->pe_MountFlags,
               ctrl_str(pe));
        if (verbose) {
            /* MiB, falling back to kiB below one: an 880K DD floppy used
             * to read as 0M. Both units are binary, and kiB only appears
             * under 1024 so the field stays five wide. Blocks are 512 bytes
             * unless a layout 6 publisher says otherwise. */
            int shift = (g_layout6 && pe->pe_BlockShift) ? pe->pe_BlockShift : 9;
            unsigned long size = (unsigned long)(pe->pe_BlockCount >> (20 - shift));
            char unit = 'M';
            if (size == 0) {
                size = (unsigned long)((pe->pe_BlockCount << shift) >> 10);
                unit = 'K';
            }
            pout(" %-5s %10lu %11lu %5lu%c %-8s",
                   cmd_name(pe->pe_ReadMode),
                   (unsigned long)pe->pe_StartLBA,
                   (unsigned long)pe->pe_BlockCount,
                   size, unit, fs_str(pe));
        }
        pout("\n");
    }
}

static void usage(void)
{
    pout("lsptres " STR(VERSION) " - list partition.resource\n"
           "Usage: lsptres [VERBOSE|V]\n"
           "  VERBOSE (V)  also show CMD / Start / Blocks / Size / FS (lines may wrap)\n"
           "\n"
           "Name:  partition name, plus \">dosname\" when mounted under another name\n"
           "Src:   MBR GPT RDB FLT   (partition scheme)\n"
           "Flags: P present  I invalid (card in, slot not on it)  B bootable  N nomount  M mounted\n"
           "       5th char: static mount (hand DOSDriver node): S kept on card removal,\n"
           "       s follows the UNMOUNT policy; - not static\n"
           "MFlg:  mount Flags the partition was mounted with\n"
           "Ctrl:  CONTROL string resolved for this mount\n"
           "DosType: the DosType the mount uses - for a mounted partition the\n"
           "       one its node carries, else the one detected on the card\n"
           "CMD:   (verbose) read command: NSCMD / TD64 / SCSI / CMD\n"
           "FS:    (verbose) filesystem the mounted handler found, e.g. FAT32\n");
}

static int run(void)
{
    struct PartResource *res;
    struct RDArgs *rda;
    LONG opt[1] = { 0 };   /* VERBOSE */
    int have_nodedt = 0;   /* publisher is layout 3 or newer */

    rda = ReadArgs("VERBOSE=V/S", opt, NULL);
    if (!rda) {
        usage();
        return 0;
    }

    res = (struct PartResource *)OpenResource(PART_RESOURCE_NAME);
    if (!res) {
        pout("%s not present (nothing scanned yet)\n",
               PART_RESOURCE_NAME);
        FreeArgs(rda);
        return 0;
    }

    /* layout stamps exist only when the publisher's header is big enough
     * (struct Library lib_PosSize at offset 18; header grew 94 -> 98) */
    {
        UWORD possize = *(UWORD *)((UBYTE *)res + 18);
        UWORD layout = possize >= 98 ? res->pr_Layout : 0;
        have_nodedt = layout >= 3;
        g_layout4 = layout >= 4;
        g_layout6 = layout >= 6;
        if (layout > PTR_LAYOUT_KNOWN)
            pout("note: resource layout v%u is newer than this tool (v%u); "
                   "appended fields are not shown\n",
                   res->pr_Layout, PTR_LAYOUT_KNOWN);
        if (opt[0] && possize >= 98)
            pout("layout v%u, entry size %u\n",
                   res->pr_Layout, res->pr_EntrySize);
    }

    {
        static struct Snap sn[SNAP_MAX];
        int total = snap_entries(&res->pr_PartList, sn);
        int shown = total > SNAP_MAX ? SNAP_MAX : total;

        view_all(sn, shown, opt[0] ? 1 : 0, have_nodedt);
        if (total > shown)
            pout("(%d more entries not shown)\n", total - shown);
    }

    FreeArgs(rda);
    return 0;
}

int main(void)
{
    int rc;

    page_begin();
    rc = run();
    page_end();
    return rc;
}
