/*
 * IdProbe — npplnx-8pu.1 runtime-evaluation probe (grows into the .10 rig).
 *
 * Loads like any plugin (<plugins>/IdProbe/IdProbe.so), and ~1.5 s after
 * NPPN_READY dumps the host's indicator/marker/allocator state to the file
 * named by $IDPROBE_OUT (default /tmp/idprobe.out), one "key=value" per
 * line. Modes via $IDPROBE_MODE:
 *   solo  (default) — host layout + allocator semantics + change-history
 *                     markers + smart-highlight occupancy of indicator 8
 *   fleet           — minimal non-destructive dump: next allocator grants,
 *                     marker 25 symbol (AnalysePlugin), indicator survival
 *                     across a DOOPEN buffer round-trip (CSVLint L5) using
 *                     $IDPROBE_FILE2 as the second buffer
 *   font            — npplnx-y2m.2: SCI_STYLEGETFONT/-SIZE readback for the
 *                     global styles; with the FontProbe test theme active,
 *                     asserts uninstalled faces resolve to the model
 *                     monospace at the SCI boundary and installed ones pass
 *
 * Build: tests/idprobe/build.sh
 */
#include "plugin.h"
#include "sci_c.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EXPORT __attribute__((visibility("default")))

__attribute__((constructor)) static void idprobe_mapped(void)
{ fprintf(stderr, "idprobe: mapped\n"); }

static NppData g_npp;
static FuncItem g_items[1];
static FILE *g_out;

static void rep(const char *k, long v)        { fprintf(g_out, "%s=%ld\n", k, v); }
static void reps(const char *k, const char *v){ fprintf(g_out, "%s=%s\n", k, v); }

/* NppData's sci handle is captured at setInfo, BEFORE the host's
 * plugin_refresh_handles() — fetch the live view at probe time. */
static GtkWidget *live_sci(void)
{
    int view = 0;
    return (GtkWidget *)(intptr_t)
        g_npp.hostMsg(NPPM_GETCURRENTSCINTILLA, 0, (long)(intptr_t)&view);
}
static sptr_t ssm(unsigned int m, uptr_t w, sptr_t l)
{ return scintilla_send_message(SCINTILLA(live_sci()), m, w, l); }

static void cmd_noop(void) {}

static void dump_layout(void)
{
    char k[64];
    for (int i = 0; i <= 31; i++) {
        long st = (long)ssm(SCI_INDICGETSTYLE, (uptr_t)i, 0);
        long fo = (long)ssm(SCI_INDICGETFORE,  (uptr_t)i, 0);
        snprintf(k, sizeof(k), "indic.%d.style", i); rep(k, st);
        snprintf(k, sizeof(k), "indic.%d.fore",  i); rep(k, fo);
    }
    for (int m = 15; m <= 31; m++) {
        snprintf(k, sizeof(k), "marker.%d.symbol", m);
        rep(k, (long)ssm(SCI_MARKERSYMBOLDEFINED, (uptr_t)m, 0));
    }
    rep("bookmarkid", g_npp.hostMsg(NPPM_GETBOOKMARKID, 0, 0));
}

static void probe_allocators(void)
{
    int base = -999; long rc;
    rc = g_npp.hostMsg(NPPM_ALLOCATEMARKER, 1, (long)(intptr_t)&base);
    rep("alloc.marker1.rc", rc); rep("alloc.marker1.base", base);
    rep("alloc.marker1.symbol", (long)ssm(SCI_MARKERSYMBOLDEFINED, (uptr_t)base, 0));

    base = -999;
    rc = g_npp.hostMsg(NPPM_ALLOCATEINDICATOR, 1, (long)(intptr_t)&base);
    rep("alloc.ind1.rc", rc); rep("alloc.ind1.base", base);
    rep("alloc.ind1.style", (long)ssm(SCI_INDICGETSTYLE, (uptr_t)base, 0));

    /* Walk the pool: 10 more grants land inside host-owned ids? */
    for (int i = 0; i < 10; i++) {
        base = -999;
        rc = g_npp.hostMsg(NPPM_ALLOCATEINDICATOR, 1, (long)(intptr_t)&base);
        char k[64]; snprintf(k, sizeof(k), "alloc.ind.walk%d", i);
        rep(k, rc ? base : -1);
    }

    /* Validation semantics */
    base = -999;
    rc = g_npp.hostMsg(NPPM_ALLOCATEINDICATOR, 0, (long)(intptr_t)&base);
    rep("alloc.ind.count0.rc", rc); rep("alloc.ind.count0.base", base);
    base = -999;
    rc = g_npp.hostMsg(NPPM_ALLOCATEINDICATOR, (unsigned long)-3, (long)(intptr_t)&base);
    rep("alloc.ind.countneg.rc", rc); rep("alloc.ind.countneg.base", base);
    base = -999;
    rc = g_npp.hostMsg(NPPM_ALLOCATEINDICATOR, 1, (long)(intptr_t)&base);
    rep("alloc.ind.afterneg.base", base);   /* pointer moved BACK? */

    base = -999;
    rc = g_npp.hostMsg(NPPM_ALLOCATECMDID, 100000, (long)(intptr_t)&base);
    rep("alloc.cmd.100000.rc", rc); rep("alloc.cmd.100000.base", base);

    /* 8pu.15 span walk: the grants above consumed 9..20 (span 1 full),
     * so the allocator must continue 27, then 44.., refuse an over-size
     * ask within one span, drain the extension, then refuse outright. */
    base = -999;
    rc = g_npp.hostMsg(NPPM_ALLOCATEINDICATOR, 1, (long)(intptr_t)&base);
    rep("alloc.span.spare.rc", rc); rep("alloc.span.spare.base", base);
    base = -999;
    rc = g_npp.hostMsg(NPPM_ALLOCATEINDICATOR, 1, (long)(intptr_t)&base);
    rep("alloc.span.ext.rc", rc); rep("alloc.span.ext.base", base);
    base = -999;
    rc = g_npp.hostMsg(NPPM_ALLOCATEINDICATOR, 20, (long)(intptr_t)&base);
    rep("alloc.span.big20.rc", rc);          /* 19 left in 45..63 */
    base = -999;
    rc = g_npp.hostMsg(NPPM_ALLOCATEINDICATOR, 19, (long)(intptr_t)&base);
    rep("alloc.span.rest19.rc", rc); rep("alloc.span.rest19.base", base);
    base = -999;
    rc = g_npp.hostMsg(NPPM_ALLOCATEINDICATOR, 1, (long)(intptr_t)&base);
    rep("alloc.span.exhausted.rc", rc);

    /* 8pu.14 ceiling: slots 44-63 must be real (style sticks, fills
     * readable, SETINDICATORCURRENT accepts 63 and still refuses 64 —
     * patch 0021's guard at the new INDICATOR_MAX). */
    ssm(SCI_APPENDTEXT, 8, (sptr_t)"ceiling\n");   /* fills need text */
    ssm(SCI_INDICSETSTYLE, 63, INDIC_BOX);
    rep("ceiling.style63", (long)ssm(SCI_INDICGETSTYLE, 63, 0));
    ssm(SCI_SETINDICATORCURRENT, 50, 0);
    ssm(SCI_INDICATORFILLRANGE, 0, 3);
    rep("ceiling.fill50.at1", (long)ssm(SCI_INDICATORVALUEAT, 50, 1));
    ssm(SCI_SETINDICATORCURRENT, 63, 0);
    rep("ceiling.cur63", (long)ssm(SCI_GETINDICATORCURRENT, 0, 0));
    ssm(SCI_SETINDICATORCURRENT, 64, 0);
    rep("ceiling.cur64.still63", (long)ssm(SCI_GETINDICATORCURRENT, 0, 0));
}

static void probe_changehistory(void)
{
    /* Host grafts changehistory.c; enable + edit, then ask both masks. */
    ssm(SCI_SETCHANGEHISTORY, 3 /* ENABLED|MARKERS */, 0);
    ssm(SCI_APPENDTEXT, 5, (sptr_t)"edit\n");
    rep("ch.markernext.mask01",   (long)ssm(SCI_MARKERNEXT, 0, 0x3));
    rep("ch.markernext.mask2124", (long)ssm(SCI_MARKERNEXT, 0, 0xF << 21));
    /* History markers are SYNTHESIZED: visible to MARKERGET, not
     * MARKERNEXT (changehistory.c comment) — dump the real bits. */
    rep("ch.markerget.line0", (long)ssm(SCI_MARKERGET, 0, 0));
    rep("ch.markerget.line1", (long)ssm(SCI_MARKERGET, 1, 0));
}

static int g_phase = 0;
static char g_first_path[2048];

static gboolean probe_fleet_phase(gpointer u);

static gboolean probe_main(gpointer u)
{
    (void)u;
    const char *mode = getenv("IDPROBE_MODE");
    const char *out  = getenv("IDPROBE_OUT");
    g_out = fopen(out ? out : "/tmp/idprobe.out", "w");
    if (!g_out) return G_SOURCE_REMOVE;

    fprintf(g_out, "handle.setinfo=%p\n", (void*)g_npp.scintillaMainHandle);
    fprintf(g_out, "handle.live=%p\n", (void*)live_sci());
    fflush(g_out);

    if (mode && !strcmp(mode, "fleet")) {
        /* Non-destructive first: what does the NEXT grant look like with
         * real plugins loaded before us? */
        dump_layout();
        int base = -999;
        long rc = g_npp.hostMsg(NPPM_ALLOCATEMARKER, 1, (long)(intptr_t)&base);
        rep("fleet.nextmarker.rc", rc); rep("fleet.nextmarker.base", base);
        base = -999;
        rc = g_npp.hostMsg(NPPM_ALLOCATEINDICATOR, 1, (long)(intptr_t)&base);
        rep("fleet.nextind.rc", rc); rep("fleet.nextind.base", base);

        /* L5: fill mark-style/incr/findmark indicators, round-trip buffers */
        g_npp.hostMsg(NPPM_GETFULLCURRENTPATH, sizeof(g_first_path),
                      (long)(intptr_t)g_first_path);
        ssm(SCI_SETINDICATORCURRENT, 22, 0);
        ssm(SCI_INDICATORFILLRANGE, 0, 4);
        ssm(SCI_SETINDICATORCURRENT, 28, 0);
        ssm(SCI_INDICATORFILLRANGE, 0, 4);
        ssm(SCI_SETINDICATORCURRENT, 31, 0);
        ssm(SCI_INDICATORFILLRANGE, 0, 4);
        rep("l5.before.ind22", (long)ssm(SCI_INDICATORVALUEAT, 22, 1));
        rep("l5.before.ind28", (long)ssm(SCI_INDICATORVALUEAT, 28, 1));
        rep("l5.before.ind31", (long)ssm(SCI_INDICATORVALUEAT, 31, 1));
        const char *f2 = getenv("IDPROBE_FILE2");
        if (f2) {
            g_npp.hostMsg(NPPM_DOOPEN, 0, (long)(intptr_t)f2);
            g_timeout_add(1200, probe_fleet_phase, NULL);
            return G_SOURCE_REMOVE;   /* finish in phase 2 */
        }
        fclose(g_out); g_out = NULL;
        return G_SOURCE_REMOVE;
    }

    if (mode && !strcmp(mode, "font")) {
        /* npplnx-y2m.2 — what font name did the host actually hand
         * Scintilla for the global styles? (SCI_STYLEGETFONT echoes the
         * SET value, so this catches the boundary substitution.) */
        static const struct { const char *k; int sid; } st[] = {
            { "default",    STYLE_DEFAULT },     /* theme: Consolas (uninstalled) */
            { "linenumber", STYLE_LINENUMBER },  /* theme: Sans (deliberate)      */
            { "bracelight", STYLE_BRACELIGHT },  /* theme: DejaVu Sans Mono       */
        };
        for (unsigned i = 0; i < sizeof(st)/sizeof(st[0]); i++) {
            char buf[256] = "", k[64];
            ssm(SCI_STYLEGETFONT, (uptr_t)st[i].sid, (sptr_t)buf);
            snprintf(k, sizeof(k), "font.%s", st[i].k); reps(k, buf);
            snprintf(k, sizeof(k), "size.%s", st[i].k);
            rep(k, (long)ssm(SCI_STYLEGETSIZE, (uptr_t)st[i].sid, 0));
        }
        fclose(g_out); g_out = NULL;
        return G_SOURCE_REMOVE;
    }

    if (mode && !strcmp(mode, "ch")) {
        /* npplnx-8pu.5 scenario: five lines, modify line 2 (0-based),
         * plant plugin-style markers 0/1 on line 4, then let the driver
         * invoke app.change-next / app.change-clear between phases. */
        ssm(SCI_SETTEXT, 0, (sptr_t)"l0\nl1\nl2\nl3\nl4\n");
        /* Clean baseline: Scintilla honours a history re-enable only on
         * an empty undo buffer — disable, empty, re-enable (the
         * changehistory_clear recipe), or the SETTEXT above counts. */
        ssm(SCI_SETCHANGEHISTORY, 0, 0);
        ssm(SCI_EMPTYUNDOBUFFER, 0, 0);
        ssm(SCI_SETCHANGEHISTORY, 3, 0);
        ssm(SCI_GOTOLINE, 0, 0);
        sptr_t pos = ssm(SCI_POSITIONFROMLINE, 2, 0);
        ssm(SCI_INSERTTEXT, (uptr_t)pos, (sptr_t)"mod ");
        ssm(SCI_MARKERADD, 4, 0);  /* plugin marker 0 on line 4 */
        ssm(SCI_MARKERADD, 4, 1);  /* plugin marker 1 on line 4 */
        for (int ln = 0; ln <= 4; ln++) {
            char k[32]; snprintf(k, sizeof(k), "ch2.markerget.l%d", ln);
            rep(k, (long)ssm(SCI_MARKERGET, (uptr_t)ln, 0));
        }
        rep("ch2.markerget.line2", (long)ssm(SCI_MARKERGET, 2, 0));
        rep("ch2.caret.line.before", (long)ssm(SCI_LINEFROMPOSITION,
            (uptr_t)ssm(SCI_GETCURRENTPOS, 0, 0), 0));
        fflush(g_out);
        g_timeout_add(2500, probe_fleet_phase, (gpointer)2);
        g_phase = 20;
        return G_SOURCE_REMOVE;
    }

    /* solo mode */
    dump_layout();
    probe_allocators();
    probe_changehistory();

    /* L2: smart highlight occupies indicator 8 on selection */
    ssm(SCI_SETTEXT, 0, (sptr_t)"word hello word tail\n");
    ssm(SCI_SETSEL, 0, 4);              /* select first "word" */
    g_timeout_add(1500, probe_fleet_phase, (gpointer)1);  /* reuse as phase 9 */
    g_phase = 8;
    return G_SOURCE_REMOVE;
}

static gboolean probe_fleet_phase(gpointer u)
{
    if (g_phase == 20) {            /* ch: after driver ran change-next */
        g_phase = 21;
        rep("ch2.caret.line.after.next", (long)ssm(SCI_LINEFROMPOSITION,
            (uptr_t)ssm(SCI_GETCURRENTPOS, 0, 0), 0));
        fflush(g_out);
        g_timeout_add(2500, probe_fleet_phase, (gpointer)3);
        return G_SOURCE_REMOVE;
    }
    if (g_phase == 21) {            /* ch: after driver ran change-clear */
        rep("ch2.markerget.line2.after.clear", (long)ssm(SCI_MARKERGET, 2, 0));
        rep("ch2.markerget.line4.after.clear", (long)ssm(SCI_MARKERGET, 4, 0));
        fclose(g_out); g_out = NULL;
        return G_SOURCE_REMOVE;
    }
    if (g_phase == 8 && u) {            /* solo finish: smart highlight */
        rep("l2.smart.ind8.at.second.word",
            (long)ssm(SCI_INDICATORVALUEAT, 8, 11));
        rep("l2.smart.ind29.at.second.word",
            (long)ssm(SCI_INDICATORVALUEAT, 29, 11));
        fclose(g_out); g_out = NULL;
        return G_SOURCE_REMOVE;
    }
    if (g_phase == 0) {                 /* fleet: back to first buffer */
        g_phase = 1;
        g_npp.hostMsg(NPPM_DOOPEN, 0, (long)(intptr_t)g_first_path);
        g_timeout_add(1200, probe_fleet_phase, NULL);
        return G_SOURCE_REMOVE;
    }
    rep("l5.after.ind22", (long)ssm(SCI_INDICATORVALUEAT, 22, 1));
    rep("l5.after.ind28", (long)ssm(SCI_INDICATORVALUEAT, 28, 1));
    rep("l5.after.ind31", (long)ssm(SCI_INDICATORVALUEAT, 31, 1));
    fclose(g_out); g_out = NULL;
    return G_SOURCE_REMOVE;
}

EXPORT void setInfo(NppData data) { g_npp = data; fprintf(stderr, "idprobe: setInfo\n"); }
EXPORT const char *getName(void) { return "IdProbe"; }
EXPORT FuncItem *getFuncsArray(int *n)
{
    strcpy(g_items[0].itemName, "IdProbe (noop)");
    g_items[0].pFunc = cmd_noop; g_items[0].cmdID = 0; g_items[0].init2Check = 0;
    *n = 1; return g_items;
}
EXPORT void beNotified(SCNotification *sn)
{
    if (sn && sn->nmhdr.code == NPPN_READY) {
        fprintf(stderr, "idprobe: READY seen\n");
        g_timeout_add(1500, probe_main, NULL);
    }
}
EXPORT long messageProc(unsigned int m, unsigned long w, long l)
{ (void)m; (void)w; (void)l; return 1; }
EXPORT int isUnicode(void) { return 1; }
