// swayinject.h - where the sway goes in one of the game's vertex programs.
//
// Shared by foliagefix.cpp (the plugin), the patch to SWSE's wind.cpp and the
// tests, so the three cannot disagree.
//
// The game writes its vertex programs in Cg, and the position has one of two starts:
//     r11 = input.Position * VS_COMMON_COMPRESSEDPOSITIONSCALE + ...OFFSET;   (models)
//     r11 = input.Position;                                    (effects, screen quads)
// Every model, plants included, is stored compressed, and Cg compiles that line to
//     MUL Ra, vertex.attrib[0], c[i];  ADD Rb, Ra, c[j];       (or one MAD)
// in ARB syntax, or with "MUL.F" and "ADD.F" in the syntax it uses for NVIDIA cards
// ("!!NVvp5.0"). Both are read here; the added lines are valid in both.
// Rb is then the position in the model's own space: the only place where "height
// above the root" means anything. Which instruction reads vertex.attrib[0] FIRST
// says nothing: Cg moves the texture projections (DP4 Rn.x, vertex.attrib[0], c[k])
// wherever it likes, often to the very top.
//
// So: find that MUL/ADD pair by what it computes, make sure Rb goes through a matrix
// (three DP4s or more) into result.position, and put the sway straight after the ADD.
// Anything else is left as the game made it:
//   - no such pair: the position is used as it comes (particles, beams, sky, HUD).
//     Their "height" is no plant's height, so swaying them would be a guess;
//   - no matrix behind it: screen space.
//
// The push by the player needs world space, which exists only where a program
// transforms twice: model -> world (the plant's own matrix) -> screen. That is the
// run of DP4s that read Rb into ONE other register W, each part written before
// anything reads it, with W then going through the camera's matrix: three DP4s or
// more against plain constants.
#ifndef SWAYINJECT_H
#define SWAYINJECT_H
#include <stdio.h>
#include <string.h>

enum { SWAY_OK = 0, SWAY_NO_ATTR0, SWAY_NO_DEQUANT, SWAY_TWO_DEQUANT, SWAY_NO_MATRIX, SWAY_NOT_POSITION,
       SWAY_TOO_LONG, SWAY_TOO_BIG, SWAY_BRANCHES, SWAY_REASONS };
static const char* const kSwayReason[SWAY_REASONS] = {
    "sways", "does not read the position", "position is not a model's (no scale and offset)",
    "two candidates for the position", "position does not go through a matrix", "that register is not the vertex position",
    "program too long to analyse", "no room for the result", "program has branches" };

#define SWAY_MAX_INS 512
struct SwayOp { char name[40]; char swz[8]; bool neg; };
struct SwayIns {
    const char* end;            // one past this line's '\n'
    char op[8];                 // "MUL" for both "MUL" (ARB) and "MUL.F" (NVIDIA's own syntax); "?" for integer and flag forms
    SwayOp dst, src[3];
    int nsrc;
};

static bool SwayIsTemp(const char* n) {
    if (n[0] != 'R' || !n[1]) return false;
    for (n++; *n; n++) if (*n < '0' || *n > '9') return false;
    return true;
}
static int SwayTempNo(const char* n) { int v = 0; for (n++; *n; n++) v = v * 10 + *n - '0'; return v; }
static bool SwayIsConst(const char* n) {            // c[12], not c[A0.x + 12]
    if (n[0] != 'c' || n[1] != '[' || !n[2]) return false;
    for (n += 2; *n && *n != ']'; n++) if (*n < '0' || *n > '9') return false;
    return n[0] == ']' && !n[1];
}
// "-c[13].w" -> name "c[13]", swizzle "w", negated. A '.' inside [] or before a word is part of the name.
static void SwayOperand(const char* a, const char* e, SwayOp* o) {
    memset(o, 0, sizeof(*o));
    while (a < e && (*a == ' ' || *a == '\t')) a++;
    while (e > a && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) e--;
    if (a < e && *a == '-') { o->neg = true; a++; }
    const char* dot = NULL;
    for (const char* p = e; p > a; p--) { if (p[-1] == ']') break; if (p[-1] == '.') { dot = p - 1; break; } }
    if (dot && e - dot - 1 >= 1 && e - dot - 1 <= 4) {
        bool sw = true;
        for (const char* p = dot + 1; p < e; p++) if (!strchr("xyzw", *p)) sw = false;
        if (sw) { memcpy(o->swz, dot + 1, e - dot - 1); e = dot; }
    }
    size_t n = e - a; if (n > sizeof(o->name) - 1) n = sizeof(o->name) - 1;
    memcpy(o->name, a, n);
}
// The instructions of a program, in order. Declarations and remarks are skipped. -1: too many, -2: it branches.
static int SwayParse(const char* src, int len, SwayIns* ins) {
    int n = 0; const char* stop = src + len;
    for (const char* l = src; l < stop; ) {
        const char* nl = (const char*)memchr(l, '\n', stop - l);
        const char* next = nl ? nl + 1 : stop; const char* e = nl ? nl : stop;
        const char* p = l; while (p < e && (*p == ' ' || *p == '\t')) p++;
        const char* semi = (const char*)memchr(p, ';', e - p);
        if (p < e && p == l && *p >= 'A' && *p <= 'Z' && semi) {
            const char* q = p; while (q < e && *q != ' ' && *q != ';') q++;
            char word[16] = { 0 }; size_t on = q - p; if (on > 15) on = 15;
            memcpy(word, p, on);
            char* suffix = strchr(word, '.'); if (suffix) *suffix++ = 0;
            static const char* const decl[] = { "PARAM", "TEMP", "ADDRESS", "ATTRIB", "OUTPUT", "OPTION", "ALIAS", "INT", "UINT", "FLOAT", "SHORT", "LONG", "BUFFER", "BUFFER4", "CENTROID", "FLAT", "NOPERSPECTIVE", "SAMPLE", NULL };
            static const char* const flow[] = { "IF", "ELSE", "ENDIF", "REP", "ENDREP", "BRK", "CONT", "CAL", "RET", "KIL", NULL };
            bool isDecl = false, isFlow = false;
            for (int k = 0; decl[k]; k++) if (!strcmp(word, decl[k])) isDecl = true;
            for (int k = 0; flow[k]; k++) if (!strcmp(word, flow[k])) isFlow = true;
            if (isFlow) return -2;                                   // branches: what is written where cannot be read off line by line
            if (!isDecl) {
                if (n >= SWAY_MAX_INS) return -1;
                SwayIns* i = &ins[n++]; memset(i, 0, sizeof(*i));
                if (strlen(word) < 8 && (!suffix || !strcmp(suffix, "F"))) strcpy(i->op, word); else strcpy(i->op, "?");
                i->end = next;
                int part = 0, depth = 0; const char* a = q;
                for (const char* c = q; c <= semi; c++) {
                    if (c < semi && *c == '[') depth++;
                    if (c < semi && *c == ']') depth--;
                    if (c == semi || (*c == ',' && !depth)) {
                        if (part == 0) SwayOperand(a, c, &i->dst);
                        else if (part <= 3) { SwayOperand(a, c, &i->src[part - 1]); i->nsrc = part; }
                        part++; a = c + 1;
                    }
                }
            }
        }
        l = next;
    }
    return n;
}
static bool SwayReads(const SwayIns* i, const char* name) {
    for (int s = 0; s < i->nsrc; s++) if (!strcmp(i->src[s].name, name)) return true;
    return false;
}
static bool SwayWritesXYZ(const SwayOp* d) { return !d->swz[0] || !strncmp(d->swz, "xyz", 3); }
static bool SwayPlain(const SwayOp* o, const char* name) { return !o->neg && !o->swz[0] && !strcmp(o->name, name); }
static bool SwayPlainConst(const SwayOp* o) { return !o->neg && !o->swz[0] && SwayIsConst(o->name); }
static int SwayMask(const SwayOp* d) {
    if (!d->swz[0]) return 15;
    int m = 0; for (const char* p = d->swz; *p; p++) m |= 1 << (int)(strchr("xyzw", *p) - "xyzw");
    return m;
}

// Is this a character's program? Those blend bones by weights: they read the weights (vertex.attrib[1]), and
// unpack each bone with FRC. Measured on the 137 programs of a running game (NVIDIA, "!!NVvp5.0"): all 38 character
// programs do both. The 2 programs with as many constant rows that do neither are the BATCHED PLANTS
// (VS_DECORATOR in the game's shader source): they pick each plant's matrix from the table by a number in the
// vertex colour. Counting constant rows alone refuses those along with the characters.
static bool SwayLooksSkinned(const char* src) {
    return strstr(src, "vertex.attrib[1]") != NULL || strstr(src, "\nFRC") != NULL;
}

// Writes the program with sway (and the push by the player, where there is a world
// space to push in) to `out`. Returns the new length, or 0 with *why set.
//   upAxis      0: the model's y is up, 1: its z (SWSE's `wind axis`)
//   attribSeed  each plant on its own phase, from vertex.attrib[1].w (SWSE: seed on AND the program reads that attribute)
//   pushed      set to whether the push went in (may be NULL)
static int SwayBuild(const char* src, int len, int upAxis, bool attribSeed, char* out, int outMax, int* why, bool* pushed) {
    static SwayIns ins[SWAY_MAX_INS];
    int dummy; if (!why) why = &dummy;
    if (pushed) *pushed = false;
    *why = SWAY_NO_ATTR0;
    if (!strstr(src, "vertex.attrib[0]")) return 0;
    int n = SwayParse(src, len, ins);
    if (n < 0) { *why = n == -2 ? SWAY_BRANCHES : SWAY_TOO_LONG; return 0; }

    // ---- the model position: attrib[0] * c[i] + c[j] into a whole register ------------------
    int at = -1; char L[40] = { 0 };
    for (int i = 0; i < n; i++) {
        const SwayIns* a = &ins[i]; int hit = -1;
        if (!SwayIsTemp(a->dst.name) || !SwayWritesXYZ(&a->dst)) continue;
        if (!strcmp(a->op, "MAD") && a->nsrc == 3 && SwayPlainConst(&a->src[2]) &&
            ((SwayPlain(&a->src[0], "vertex.attrib[0]") && SwayPlainConst(&a->src[1])) ||
             (SwayPlain(&a->src[1], "vertex.attrib[0]") && SwayPlainConst(&a->src[0])))) hit = i;
        else if (!strcmp(a->op, "MUL") && a->nsrc == 2 &&
                 ((SwayPlain(&a->src[0], "vertex.attrib[0]") && SwayPlainConst(&a->src[1])) ||
                  (SwayPlain(&a->src[1], "vertex.attrib[0]") && SwayPlainConst(&a->src[0])))) {
            for (int k = i + 1; k < n; k++) {
                const SwayIns* b = &ins[k];
                if (!strcmp(b->op, "ADD") && b->nsrc == 2 && SwayIsTemp(b->dst.name) && SwayWritesXYZ(&b->dst) &&
                    ((SwayPlain(&b->src[0], a->dst.name) && SwayPlainConst(&b->src[1])) ||
                     (SwayPlain(&b->src[1], a->dst.name) && SwayPlainConst(&b->src[0])))) { hit = k; break; }
                if (!strcmp(b->dst.name, a->dst.name)) break;          // overwritten before any offset was added
            }
        }
        if (hit < 0) continue;
        if (at >= 0) { *why = SWAY_TWO_DEQUANT; return 0; }
        at = hit; strcpy(L, ins[hit].dst.name);
    }
    if (at < 0) { *why = SWAY_NO_DEQUANT; return 0; }

    // ---- it must go through a matrix, and reach result.position ------------------------------
    // While L holds the position (until something writes L again): who reads it?
    int nDP4 = 0, lastW = -1, firstW = -1, wMask = 0; char W[40] = { 0 }; bool oneW = true;
    for (int i = at + 1; i < n; i++) {
        const SwayIns* a = &ins[i];
        if (!strcmp(a->op, "DP4") && SwayReads(a, L)) {
            nDP4++;
            if (SwayIsTemp(a->dst.name) && strcmp(a->dst.name, L) && (!W[0] || !strcmp(W, a->dst.name))) {
                if (!W[0]) { strcpy(W, a->dst.name); firstW = i; }
                lastW = i; wMask |= SwayMask(&a->dst);
            } else oneW = false;                                       // straight to the screen, or a second register
        }
        if (!strcmp(a->dst.name, L)) break;
    }
    if (nDP4 < 3) { *why = SWAY_NO_MATRIX; return 0; }
    {
        unsigned long long taint = 1ull << (SwayTempNo(L) & 63); bool reached = false;
        for (int i = at + 1; i < n && !reached; i++) {
            const SwayIns* a = &ins[i]; bool reads = false;
            for (int s = 0; s < a->nsrc; s++) if (SwayIsTemp(a->src[s].name) && (taint >> (SwayTempNo(a->src[s].name) & 63) & 1)) reads = true;
            if (reads && !strncmp(a->dst.name, "result.position", 15)) reached = true;
            if (SwayIsTemp(a->dst.name)) {
                unsigned long long bit = 1ull << (SwayTempNo(a->dst.name) & 63);
                if (reads) taint |= bit; else if (!a->dst.swz[0]) taint &= ~bit;
            }
        }
        if (!reached) { *why = SWAY_NOT_POSITION; return 0; }
    }

    const char* up = upAxis == 0 ? "y" : "z";
    const char* h1 = "x";
    const char* h2 = upAxis == 0 ? "z" : "y";

    // ---- world space, for the push ------------------------------------------------------------
    bool push = oneW && W[0] && (wMask & (1 << (int)(strchr("xyzw", *h1) - "xyzw"))) && (wMask & (1 << (int)(strchr("xyzw", *h2) - "xyzw")));
    if (push) {
        for (int i = firstW; i <= lastW; i++) if (SwayReads(&ins[i], W)) push = false;       // read before it was whole
        int wDP4 = 0;                                                                         // W times the camera's matrix, which is constants
        for (int i = lastW + 1; i < n; i++) {
            const SwayIns* b = &ins[i];
            if (!strcmp(b->op, "DP4") && b->nsrc == 2 &&
                ((SwayPlain(&b->src[0], W) && SwayPlainConst(&b->src[1])) || (SwayPlain(&b->src[1], W) && SwayPlainConst(&b->src[0])))) wDP4++;
            else if (SwayReads(b, W) && !strcmp(b->op, "DP4")) push = false;                  // some other matrix: not the camera's
            if (!strcmp(b->dst.name, W)) break;
        }
        if (wDP4 < 3) push = false;                                                           // W is the screen position already
    }

    char inj[640], psh[1536]; psh[0] = 0;
    snprintf(inj, sizeof(inj),
             "MAD swseT.x, %s, swsek.x, swsew.w;\n"
             "FRC swseT.x, swseT.x;\n"
             "MAD swseT.y, swseT.x, swsek.y, swsek.z;\n"
             "ABS swseT.y, swseT.y;\n"
             "MAD swseT.y, swseT.y, -swsek.y, swsek.w;\n"
             "MAX swseT.w, %s.%s, swsec.x;\n"
             "MUL swseT.x, swseT.w, swsew.y;\n"
             "ADD swseT.x, swseT.x, swsec.y;\n"
             "RCP swseT.x, swseT.x;\n"
             "MUL swseT.w, swseT.w, swseT.x;\n"
             "MUL swseT.z, swseT.y, swseT.w;\n"
             "MAD %s.%s, swseT.z, swsew.x, %s.%s;\n"
             "MAD %s.%s, swseT.z, swsew.z, %s.%s;\n",
             attribSeed ? "vertex.attrib[1].w" : "swsek.w", L, up, L, h1, L, h1, L, h2, L, h2);
    if (push) snprintf(psh, sizeof(psh),
             "SUB swseU.x, %s.%s, swsep.%s;\n"
             "SUB swseU.z, %s.%s, swsep.%s;\n"
             "MUL swseU.y, swseU.x, swseU.x;\n"
             "MAD swseU.y, swseU.z, swseU.z, swseU.y;\n"
             "ADD swseU.y, swseU.y, swsec.w;\n"
             "RSQ swseU.w, swseU.y;\n"
             "MAD swseU.y, -swseU.y, swsep.w, swsec.y;\n"
             "MAX swseU.y, swseU.y, swsec.x;\n"
             "MUL swseU.y, swseU.y, swseq.x;\n"
             "MAX swseT.x, %s.%s, swsec.x;\n"
             "MAD swseT.x, swseT.x, -swseq.y, swsec.y;\n"
             "MAX swseT.x, swseT.x, swsec.x;\n"
             "MUL swseU.y, swseU.y, swseT.x;\n"
             "MUL swseU.y, swseU.y, swseT.w;\n"
             "MUL swseU.x, swseU.x, swseU.w;\n"
             "MUL swseU.z, swseU.z, swseU.w;\n"
             "MAD %s.%s, swseU.x, swseU.y, %s.%s;\n"
             "MAD %s.%s, swseU.z, swseU.y, %s.%s;\n",
             W, h1, h1, W, h2, h2, L, up, W, h1, W, h1, W, h2, W, h2);
    static const char decl[] = "PARAM swsew = program.env[0];\n"
                               "PARAM swsep = program.env[1];\n"
                               "PARAM swseq = program.env[2];\n"
                               "PARAM swsek = { 0.137, 2.0, -1.0, 1.0 };\n"
                               "PARAM swsec = { 0.0, 1.0, 0.5, 0.0001 };\n"
                               "TEMP swseT;\n"
                               "TEMP swseU;\n";
    const char* hdr = (const char*)memchr(src, '\n', len);
    if (!hdr) { *why = SWAY_NO_ATTR0; return 0; }
    hdr++;
    const char* a = ins[at].end;                       // the sway goes here
    const char* w = push ? ins[lastW].end : a;         // and the push here
    int nd = (int)strlen(decl), ni = (int)strlen(inj), np = (int)strlen(psh);
    if (len + nd + ni + np + 16 >= outMax) { *why = SWAY_TOO_BIG; return 0; }
    int o = 0;
    memcpy(out + o, src, hdr - src); o += (int)(hdr - src);
    memcpy(out + o, decl, nd); o += nd;
    memcpy(out + o, hdr, a - hdr); o += (int)(a - hdr);
    memcpy(out + o, inj, ni); o += ni;
    memcpy(out + o, a, w - a); o += (int)(w - a);
    memcpy(out + o, psh, np); o += np;
    memcpy(out + o, w, src + len - w); o += (int)(src + len - w);
    out[o] = 0;
    if (pushed) *pushed = push;
    *why = SWAY_OK;
    return o;
}
#endif
