/*
 * code_generator.c - Z80 -> C emission for the SMS/GG recompiler.
 *
 * cg_probe: coverage report (what opcodes/CF shapes the ROM actually uses).
 * cg_emit:  the real translator - every discovered function becomes a C
 *           function; every instruction becomes faithful C built on the
 *           verified z80_ops.h semantic core. There are NO stubs: an opcode
 *           the emitter cannot translate is a hard generation error
 *           (cg_fail -> exit), per PRINCIPLES #12.
 *
 * Model (matches the nesrecomp/genesis sibling model):
 *   - One C function per (bank,addr) entry; intra-function jumps are C `goto`
 *     to L_<addr> labels; tail jumps to other entries are `callee(); return;`.
 *   - CALL pushes the Z80 return address onto the modeled stack and C-calls the
 *     callee; RET pops it and `return;`s. So s->sp stays the authentic Z80 SP
 *     (POP-the-return-address idioms work) while the C call stack mirrors the
 *     Z80 call graph.
 *   - Computed transfers (JP (HL)/(IX)/(IY), unknown targets) route through
 *     call_by_address(), which the runner resolves (generated function or
 *     hybrid interpreter) and which logs a dispatch miss on the unknown path.
 *   - Per-instruction T-states accumulate into s->cyc (drives line/frame
 *     timing in the runner).
 */
#include "code_generator.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <direct.h>
#define CG_MKDIR(p) _mkdir(p)
#else
#include <sys/stat.h>
#define CG_MKDIR(p) mkdir(p, 0755)
#endif

/* ======================================================================== *
 *  cg_probe - coverage report (unchanged)                                  *
 * ======================================================================== */

/* histogram key: prefix (0..6) << 8 | opcode */
static inline int hkey(const Z80Insn *in){ return (in->prefix << 8) | in->opcode; }

static const char *PFX[] = {"--","CB","ED","DD","FD","DDCB","FDCB"};

void cg_probe(const SmsRom *rom, const FuncList *fl){
    int n = fl->count;
    uint16_t *entries = (uint16_t*)malloc((size_t)(n>0?n:1)*sizeof(uint16_t));

    static int hist[7*256]; memset(hist,0,sizeof(hist));
    long total_insn=0, total_bytes=0;
    int  pfx_count[7]={0};
    int  n_call=0, n_call_cond=0, n_ret=0, n_jump=0, n_jump_cond=0;
    int  n_computed_jump=0;
    int  n_truncated=0, n_illegal=0;
    int  traced_funcs=0;
    uint16_t maxaddr=0;

    for (int i=0;i<n;i++){
        if (!fl->items[i].is_entry) continue;
        TraceResult tr;
        int visible=ff_visible_entries(fl,fl->items[i].addr,fl->items[i].bank,entries,n);
        trace_function(rom, fl->items[i].addr, fl->items[i].bank, entries, visible, &tr);
        traced_funcs++;
        if (tr.truncated) n_truncated++;
        for (int k=0;k<tr.insn_count;k++){
            const Z80Insn *in=&tr.insns[k].insn;
            hist[hkey(in)]++;
            pfx_count[in->prefix]++;
            total_insn++; total_bytes += in->length;
            if (tr.insns[k].addr > maxaddr) maxaddr = tr.insns[k].addr;
            if (in->illegal) n_illegal++;
            switch (in->cf){
                case Z80_CF_CALL: n_call++; break;
                case Z80_CF_CALL_COND: n_call_cond++; break;
                case Z80_CF_RET: case Z80_CF_RET_COND: n_ret++; break;
                case Z80_CF_JUMP: if (!in->has_target) n_computed_jump++; else n_jump++; break;
                case Z80_CF_JUMP_COND: n_jump_cond++; break;
                default: break;
            }
        }
        trace_free(&tr);
    }
    free(entries);

    int distinct=0; for (int k=0;k<7*256;k++) if (hist[k]) distinct++;

    int bankhist[64]={0}, fixed_entries=0;
    for (int i=0;i<n;i++){
        if (!fl->items[i].is_entry) continue;
        int b=fl->items[i].bank;
        if (b<0) fixed_entries++; else if (b<64) bankhist[b]++;
    }

    printf("\n===== coverage probe =====\n");
    printf("functions (entries):   %d\n", n);
    printf("entries by bank:       fixed(0/1)=%d", fixed_entries);
    for (int b=0;b<64;b++) if (bankhist[b]) printf(" b%d=%d", b, bankhist[b]);
    printf("\n");
    printf("functions traced:      %d\n", traced_funcs);
    printf("instructions decoded:  %ld  (%ld bytes)\n", total_insn, total_bytes);
    printf("distinct (pfx,opcode): %d\n", distinct);
    printf("max code address seen: 0x%04X\n", maxaddr);
    printf("prefix breakdown:      ");
    for (int p=0;p<7;p++) if (pfx_count[p]) printf("%s=%d ", PFX[p], pfx_count[p]);
    printf("\n");
    printf("control flow:          CALL=%d CALLcc=%d RET=%d JP/JR=%d JPcc/JRcc=%d computed-JP=%d\n",
           n_call, n_call_cond, n_ret, n_jump, n_jump_cond, n_computed_jump);
    printf("decode issues:         truncated-funcs=%d illegal-insns=%d\n", n_truncated, n_illegal);

    printf("\ntop opcodes:\n");
    for (int rank=0; rank<20; rank++){
        int best=-1, bestv=0;
        for (int k=0;k<7*256;k++) if (hist[k]>bestv){ bestv=hist[k]; best=k; }
        if (best<0) break;
        printf("  %-4s %02X  x%d\n", PFX[best>>8], best&0xFF, bestv);
        hist[best]=0;
    }
    printf("==========================\n\n");
}

/* ======================================================================== *
 *  cg_emit - the Z80 -> C translator                                       *
 * ======================================================================== */

static const FuncList   *G_FL;   /* function table (target name lookups) */
static const TraceResult*G_TR;   /* trace of the function being emitted  */
/* Path-dependent computed calls in the function being emitted: `push cont` at G_AMB_PUSH[i],
 * `jp (hl)` at G_AMB_JP[i], with a label in between (some paths reach the jp without the push,
 * e.g. Golvellius $3D50 `jr z,$3D60` skips $3D59 `push bc` before $3D6A `jp (hl)`). The push
 * records SP in a local `_ccsp_<jp>`; the jp is a computed call only if SP still matches,
 * otherwise a plain tail jump. Without this, the no-push path resumed at the continuation. */
#define MAX_AMB 64
static uint16_t G_AMB_PUSH[MAX_AMB], G_AMB_JP[MAX_AMB];
static int      G_NAMB;
static int amb_by_jp(uint16_t a){ for (int i=0;i<G_NAMB;i++) if (G_AMB_JP[i]==a) return i; return -1; }
static void emit_push_tag(FILE *o, uint16_t a){
    for (int i=0;i<G_NAMB;i++) if (G_AMB_PUSH[i]==a) fprintf(o,"    _ccsp_%04X = s->sp;   /* path-dependent push (see G_AMB_PUSH) */\n", G_AMB_JP[i]);
}
static const GameConfig *G_CFG;  /* for [insn_hooks] */
static int G_IH_USED[GC_MAX_IH];        /* [insn_hooks] entry -> times emitted */
/* Index of the [insn_hooks] entry at `a` for a function of bank `fbank`, or -1. A function without a
 * bank of its own runs in its slot's own bank (address >> 14), so `bank = 1` keeps a hook at $4000-$7FFF
 * out of other banks a game pages into that slot. */
static int insn_hook_at(uint16_t a, int fbank){
    if (!G_CFG) return -1;
    int bank = fbank>=0 ? fbank : (a<0x400 ? 0 : a>>14);
    for (int h=0; h<G_CFG->ih_n; h++)
        if (G_CFG->ih_addr[h]==a && (G_CFG->ih_bank[h]<0 || G_CFG->ih_bank[h]==bank)) return h;
    return -1;
}
static const BankState  *G_BS;   /* live slot-bank state at the current insn */

/* rotating scratch buffers for composed operand expressions */
#define SBSZ 320
static char *sbuf(void){ static char pool[8][SBSZ]; static int i=0; i=(i+1)&7; return pool[i]; }

/* Hard generation error - never emit a stub (PRINCIPLES #12). */
static void cg_fail(const Z80Insn *in){
    fprintf(stderr,
        "[cg_emit] FATAL: unhandled opcode (pfx=%d op=0x%02X \"%s\") - "
        "no stub allowed (PRINCIPLES #12). Fix the emitter.\n",
        in->prefix, in->opcode, in->text);
    exit(3);
}

/* ---- register operand expressions ---- */
/* 8-bit register names by field index (6 = (HL)/(IX+d), handled separately). */
static const char *RN8[8] = {"s->b","s->c","s->d","s->e","s->h","s->l","","s->a"};

typedef struct {
    const char *idx;        /* "s->ix" / "s->iy" under DD/FD, else NULL */
    bool        uses_disp;  /* DD/FD memory form ((IX+d)) */
    int         disp;
} OpCtx;

/* Does this (unprefixed) base opcode reference (HL)? (Mirror of the decoder's
 * predicate; under DD/FD the same set become (IX+d)/(IY+d).) */
static bool uses_hlmem(uint8_t op){
    if (op==0x34 || op==0x35 || op==0x36) return true;   /* INC/DEC/LD (HL),n */
    if (op==0x76) return false;                           /* HALT */
    if ((op & 0xC7)==0x46) return true;                   /* LD r,(HL) */
    if ((op & 0xF8)==0x70) return true;                   /* LD (HL),r */
    if ((op & 0xC7)==0x86) return true;                   /* ALU A,(HL) */
    return false;
}

/* Read expression for 8-bit field f. Memory operands assume a local `ea`. */
static const char *r8r(const OpCtx *c, int f){
    char *b = sbuf();
    if (f==6) snprintf(b,SBSZ,"sms_read8(ea)");
    else if (c->idx && !c->uses_disp && f==4) snprintf(b,SBSZ,"(uint8_t)(%s >> 8)", c->idx);
    else if (c->idx && !c->uses_disp && f==5) snprintf(b,SBSZ,"(uint8_t)(%s)", c->idx);
    else snprintf(b,SBSZ,"%s", RN8[f]);
    return b;
}
/* Full write statement for 8-bit field f := (val). */
static const char *r8w(const OpCtx *c, int f, const char *val){
    char *b = sbuf();
    if (f==6) snprintf(b,SBSZ,"sms_write8(ea, (uint8_t)(%s));", val);
    else if (c->idx && !c->uses_disp && f==4)
        snprintf(b,SBSZ,"%s = (uint16_t)((%s & 0x00FFu) | ((uint16_t)(uint8_t)(%s) << 8));", c->idx,c->idx,val);
    else if (c->idx && !c->uses_disp && f==5)
        snprintf(b,SBSZ,"%s = (uint16_t)((%s & 0xFF00u) | (uint8_t)(%s));", c->idx,c->idx,val);
    else snprintf(b,SBSZ,"%s = (uint8_t)(%s);", RN8[f], val);
    return b;
}

/* 16-bit pair (rp table: 0 BC,1 DE,2 HL/IX,3 SP). */
static const char *rpr(const OpCtx *c, int p){
    char *b = sbuf();
    switch (p){
        case 0: snprintf(b,SBSZ,"z80_bc(s)"); break;
        case 1: snprintf(b,SBSZ,"z80_de(s)"); break;
        case 2: snprintf(b,SBSZ,"%s", c->idx ? c->idx : "z80_hl(s)"); break;
        default:snprintf(b,SBSZ,"s->sp"); break;
    }
    return b;
}
static const char *rpw(const OpCtx *c, int p, const char *val){
    char *b = sbuf();
    switch (p){
        case 0: snprintf(b,SBSZ,"z80_set_bc(s, %s);", val); break;
        case 1: snprintf(b,SBSZ,"z80_set_de(s, %s);", val); break;
        case 2:
            if (c->idx) snprintf(b,SBSZ,"%s = (uint16_t)(%s);", c->idx, val);
            else        snprintf(b,SBSZ,"z80_set_hl(s, %s);", val);
            break;
        default:snprintf(b,SBSZ,"s->sp = (uint16_t)(%s);", val); break;
    }
    return b;
}
/* 16-bit pair for PUSH/POP (rp2 table: 0 BC,1 DE,2 HL/IX,3 AF). */
static const char *rp2r(const OpCtx *c, int p){
    char *b = sbuf();
    switch (p){
        case 0: snprintf(b,SBSZ,"z80_bc(s)"); break;
        case 1: snprintf(b,SBSZ,"z80_de(s)"); break;
        case 2: snprintf(b,SBSZ,"%s", c->idx ? c->idx : "z80_hl(s)"); break;
        default:snprintf(b,SBSZ,"z80_af(s)"); break;
    }
    return b;
}
static const char *rp2w(const OpCtx *c, int p, const char *val){
    char *b = sbuf();
    switch (p){
        case 0: snprintf(b,SBSZ,"z80_set_bc(s, %s);", val); break;
        case 1: snprintf(b,SBSZ,"z80_set_de(s, %s);", val); break;
        case 2:
            if (c->idx) snprintf(b,SBSZ,"%s = (uint16_t)(%s);", c->idx, val);
            else        snprintf(b,SBSZ,"z80_set_hl(s, %s);", val);
            break;
        default:snprintf(b,SBSZ,"z80_set_af(s, %s);", val); break;
    }
    return b;
}

/* ---- condition codes ---- */
static const char *cond(int cc){
    static const char *C[8] = {
        "!(s->f & Z80_FLAG_Z)","(s->f & Z80_FLAG_Z)",
        "!(s->f & Z80_FLAG_C)","(s->f & Z80_FLAG_C)",
        "!(s->f & Z80_FLAG_P)","(s->f & Z80_FLAG_P)",
        "!(s->f & Z80_FLAG_S)","(s->f & Z80_FLAG_S)",
    };
    return C[cc & 7];
}

/* ---- T-state cost (NMOS Z80; conditional taken-extra added at the branch) -- */
static const uint8_t base_cyc[256] = {
/*       0  1  2  3  4  5  6  7  8  9  A  B  C  D  E  F */
/*00*/   4,10, 7, 6, 4, 4, 7, 4, 4,11, 7, 6, 4, 4, 7, 4,
/*10*/   8,10, 7, 6, 4, 4, 7, 4,12,11, 7, 6, 4, 4, 7, 4,
/*20*/   7,10,16, 6, 4, 4, 7, 4, 7,11,16, 6, 4, 4, 7, 4,
/*30*/   7,10,13, 6,11,11,10, 4, 7,11,13, 6, 4, 4, 7, 4,
/*40*/   4, 4, 4, 4, 4, 4, 7, 4, 4, 4, 4, 4, 4, 4, 7, 4,
/*50*/   4, 4, 4, 4, 4, 4, 7, 4, 4, 4, 4, 4, 4, 4, 7, 4,
/*60*/   4, 4, 4, 4, 4, 4, 7, 4, 4, 4, 4, 4, 4, 4, 7, 4,
/*70*/   7, 7, 7, 7, 7, 7, 4, 7, 4, 4, 4, 4, 4, 4, 7, 4,
/*80*/   4, 4, 4, 4, 4, 4, 7, 4, 4, 4, 4, 4, 4, 4, 7, 4,
/*90*/   4, 4, 4, 4, 4, 4, 7, 4, 4, 4, 4, 4, 4, 4, 7, 4,
/*A0*/   4, 4, 4, 4, 4, 4, 7, 4, 4, 4, 4, 4, 4, 4, 7, 4,
/*B0*/   4, 4, 4, 4, 4, 4, 7, 4, 4, 4, 4, 4, 4, 4, 7, 4,
/*C0*/   5,10,10,10,10,11, 7,11, 5,10,10, 0,10,17, 7,11,
/*D0*/   5,10,10,11,10,11, 7,11, 5, 4,10,11,10, 0, 7,11,
/*E0*/   5,10,10,19,10,11, 7,11, 5, 4,10, 4,10, 0, 7,11,
/*F0*/   5,10,10, 4,10,11, 7,11, 5, 6,10, 4,10, 0, 7,11,
};

static int ed_cyc(uint8_t op){
    if (op==0xB0||op==0xB8||op==0xB1||op==0xB9||
        op==0xB2||op==0xBA||op==0xB3||op==0xBB) return 0;   /* repeating: loop adds */
    if ((op>=0xA0&&op<=0xA3)||(op>=0xA8&&op<=0xAB)) return 16; /* one-shot block */
    if ((op&0xC7)==0x40) return 12;   /* IN r,(C)  */
    if ((op&0xC7)==0x41) return 12;   /* OUT (C),r */
    if ((op&0xCF)==0x42) return 15;   /* SBC HL,rp */
    if ((op&0xCF)==0x4A) return 15;   /* ADC HL,rp */
    if ((op&0xCF)==0x43) return 20;   /* LD (nn),rp */
    if ((op&0xCF)==0x4B) return 20;   /* LD rp,(nn) */
    if ((op&0xC7)==0x44) return 8;    /* NEG */
    if ((op&0xC7)==0x45) return 14;   /* RETN/RETI */
    if ((op&0xC7)==0x46) return 8;    /* IM */
    if (op==0x47||op==0x4F||op==0x57||op==0x5F) return 9;   /* LD I/R/A,* */
    if (op==0x67||op==0x6F) return 18; /* RRD/RLD */
    return 8;
}

static int cyc_base(const Z80Insn *in){
    switch (in->prefix){
        case Z80_PFX_CB: { int z=in->opcode&7,x=in->opcode>>6; return (z==6)?(x==1?12:15):8; }
        case Z80_PFX_DDCB: case Z80_PFX_FDCB: return (in->opcode>>6)==1 ? 20 : 23;
        case Z80_PFX_DD: case Z80_PFX_FD:
            /* LD (IX/IY+d),n (opcode 36) is 19 T-states, not base(10)+4+8=22:
             * the immediate-store form's write phase is not extended the way
             * the other indexed ops are, so the generic +8 displacement penalty
             * over-charges it by 3. Every other DD/FD+disp op (ld r,(ix+d),
             * ld (ix+d),r, ALU (ix+d)=19; inc/dec (ix+d)=23) is exact. */
            if (in->opcode == 0x36) return 19;
            return base_cyc[in->opcode] + 4 + (in->uses_disp ? 8 : 0);
        case Z80_PFX_ED: return ed_cyc(in->opcode);
        default: return base_cyc[in->opcode];
    }
}

/* ---- target resolution ---- */
static bool tr_has(uint16_t a){
    for (int i=0;i<G_TR->insn_count;i++) if (G_TR->insns[i].addr==a) return true;
    return false;
}
/* Instruction k can continue at addr+len (no transfer, not-taken jp/jr/djnz/ret cc, a call's
 * return, halt) but the next emitted instruction is not that address (overlapping decode or the
 * trace stopped): the emitter must jump there explicitly. A single block-I/O insn stopped at an
 * entry already emits its own call_by_address. Sets *nx = the real successor. */
static int G_GAPS;   /* count per run (summary line) */
static bool fallthrough_gap(const TraceResult *t, int k, uint16_t *nx){
    const Z80Insn *in = &t->insns[k].insn;
    if (!(in->cf==Z80_CF_NONE || in->cf==Z80_CF_JUMP_COND || in->cf==Z80_CF_CALL ||
          in->cf==Z80_CF_CALL_COND || in->cf==Z80_CF_RET_COND)) return false;
    *nx = (uint16_t)(t->insns[k].addr + in->length);
    if (k+1 < t->insn_count && t->insns[k+1].addr == *nx) return false;
    if (in->cf==Z80_CF_NONE && z80_is_blockio_single(in)){
        bool has=false; for (int i=0;i<t->insn_count;i++) if (t->insns[i].addr==*nx){ has=true; break; }
        if (!has) return false;     /* emitter already tail-calls the next entry */
    }
    return true;
}
/* Distinct runtime banks for which an entry exists at address T (a -1/fixed
 * entry maps to the slot's default bank). >1 means the address is bank-
 * MULTIPLEXED: different code runs depending on the live slot bank. */
static int target_runtime_bank_count(uint16_t T){
    int rbs[64], n=0;
    for (int i=0;i<G_FL->count;i++){
        if (!G_FL->items[i].is_entry || G_FL->items[i].addr!=T) continue;
        int b = G_FL->items[i].bank;
        int rb = (b >= 0) ? b : (T >> 14);
        bool dup=false; for (int e=0;e<n;e++) if (rbs[e]==rb){ dup=true; break; }
        if (!dup && n < 64) rbs[n++]=rb;
    }
    return n;
}
static const char *name_for_target(uint16_t T){
    /* A single discovered variant does not prove the live mapping. A later
     * profile can expose an address used by several banks; even before that,
     * an unobserved bank must fall back rather than execute another bank's C.
     * Keep all pageable call/tail targets behind the generated live-bank
     * dispatch. Only the mapper's fixed first 1 KiB permits a direct call. */
    if (T >= 0x0400) return NULL;
    /* A bank-multiplexed address must dispatch on the LIVE slot bank at runtime,
     * not on the bank our static walk happened to infer at this site: the same
     * call site can be reached with different banks, so a direct call to one
     * variant would miscompile. Defer to call_by_address (which switches on
     * sms_slot_bank) — still fully static, and correct for every invocation. */
    if (target_runtime_bank_count(T) > 1) return NULL;
    /* Resolve under the call site's bank context first (so a banked call like
     * `ld ($FFFE),3 ; call $4006` binds func_4006_b3, not the bank-1 reading). */
    int idx = -1;
    if (G_BS){
        int bank;
        if (bankstate_target(G_BS, T, &bank))
            idx = funclist_find(G_FL, T, bank);
    }
    /* An entry in a different bank is never a substitute for an unresolved
     * physical target. Let live-bank dispatch handle missing/unknown mappings. */
    if (idx>=0 && G_FL->items[idx].is_entry) return G_FL->items[idx].name;
    return NULL;
}
/* A native call is legal only under the live bank. The reference build uses
 * the generic dispatcher; the native build bypasses its address switch while
 * retaining the same bank guard and exact unknown-target fallback. */
static void format_native_call(char *out,size_t cap,uint16_t T){
    if(T<0x400){
        const char *nm=name_for_target(T);
        if(nm){snprintf(out,cap,"%s();",nm);return;}
    }else if(G_BS && T<0xc000){
        int bank;
        if(bankstate_target(G_BS,T,&bank)){
            int idx=funclist_find(G_FL,T,bank);
            int physical=bank>=0?bank:T>>14;
            if(idx<0)idx=funclist_find(G_FL,T,physical);
            if(idx>=0 && G_FL->items[idx].is_entry){
                snprintf(out,cap,"SMS_CALL_BANKED(0x%04X,%d,%s);",T,physical,G_FL->items[idx].name);return;
            }
        }
    }
    snprintf(out,cap,"call_by_address(0x%04X);",T);
}

/* ---- ALU A,(operand) ---- */
static void emit_alu(FILE *o, int y, const char *V){
    switch (y){
        case 0: fprintf(o,"        s->a = z80_add8(s, s->a, %s, 0);\n", V); break;
        case 1: fprintf(o,"        s->a = z80_add8(s, s->a, %s, z80f_c(s));\n", V); break;
        case 2: fprintf(o,"        s->a = z80_sub8(s, s->a, %s, 0);\n", V); break;
        case 3: fprintf(o,"        s->a = z80_sub8(s, s->a, %s, z80f_c(s));\n", V); break;
        case 4: fprintf(o,"        s->a = z80_and8(s, s->a, %s);\n", V); break;
        case 5: fprintf(o,"        s->a = z80_xor8(s, s->a, %s);\n", V); break;
        case 6: fprintf(o,"        s->a = z80_or8(s, s->a, %s);\n", V); break;
        default:fprintf(o,"        z80_cp8(s, s->a, %s);\n", V); break;
    }
}

/* ---- unprefixed + DD/FD plain group ---- */
static void emit_plain(FILE *o, const Z80Insn *in, const OpCtx *c){
    uint8_t op = in->opcode;
    int x=op>>6, y=(op>>3)&7, z=op&7, p=(op>>4)&3, q=(op>>3)&1;

    if (uses_hlmem(op)){
        if (c->idx) fprintf(o,"        uint16_t ea = (uint16_t)(%s + (%d));\n", c->idx, c->disp);
        else        fprintf(o,"        uint16_t ea = z80_hl(s);\n");
    }

    if (x==0){
        if (z==0){
            if (y==0) fprintf(o,"        ; /* nop */\n");
            else if (y==1) fprintf(o,"        { uint8_t t; t=s->a; s->a=s->a_; s->a_=t; t=s->f; s->f=s->f_; s->f_=t; }\n");
            else cg_fail(in);   /* y 2..7 are control flow */
            return;
        }
        if (z==1){
            if (q==0){ char v[32]; snprintf(v,sizeof v,"0x%04X", in->imm);
                       fprintf(o,"        %s\n", rpw(c,p,v)); }
            else { char v[160]; snprintf(v,sizeof v,"z80_add16(s, %s, %s)",
                       c->idx ? c->idx : "z80_hl(s)", rpr(c,p));
                   fprintf(o,"        %s\n", rpw(c,2,v)); }
            return;
        }
        if (z==2){
            if (q==0){
                if (p==0) fprintf(o,"        sms_write8(z80_bc(s), s->a);\n");
                else if (p==1) fprintf(o,"        sms_write8(z80_de(s), s->a);\n");
                else if (p==2) fprintf(o,"        sms_write16(0x%04X, %s);\n", in->imm, c->idx ? c->idx : "z80_hl(s)");
                else fprintf(o,"        sms_write8(0x%04X, s->a);\n", in->imm);
            } else {
                if (p==0) fprintf(o,"        s->a = sms_read8(z80_bc(s));\n");
                else if (p==1) fprintf(o,"        s->a = sms_read8(z80_de(s));\n");
                else if (p==2){ char v[40]; snprintf(v,sizeof v,"sms_read16(0x%04X)", in->imm);
                                fprintf(o,"        %s\n", rpw(c,2,v)); }
                else fprintf(o,"        s->a = sms_read8(0x%04X);\n", in->imm);
            }
            return;
        }
        if (z==3){ char v[160]; snprintf(v,sizeof v,"(uint16_t)(%s %s 1)", rpr(c,p), q==0?"+":"-");
                   fprintf(o,"        %s\n", rpw(c,p,v)); return; }
        if (z==4){ char v[160]; snprintf(v,sizeof v,"z80_inc8(s, %s)", r8r(c,y));
                   fprintf(o,"        %s\n", r8w(c,y,v)); return; }
        if (z==5){ char v[160]; snprintf(v,sizeof v,"z80_dec8(s, %s)", r8r(c,y));
                   fprintf(o,"        %s\n", r8w(c,y,v)); return; }
        if (z==6){ char v[32]; snprintf(v,sizeof v,"0x%02X", (uint8_t)in->imm);
                   fprintf(o,"        %s\n", r8w(c,y,v)); return; }
        /* z==7 */{
            static const char *R[8] = {"z80_rlca","z80_rrca","z80_rla","z80_rra",
                                       "z80_daa","z80_cpl","z80_scf","z80_ccf"};
            fprintf(o,"        %s(s);\n", R[y]); return;
        }
    }

    if (x==1){   /* LD r,r' (HALT 0x76 handled by caller) */
        char v[160]; snprintf(v,sizeof v,"%s", r8r(c,z));
        fprintf(o,"        %s\n", r8w(c,y,v)); return;
    }

    if (x==2){   /* ALU A,r */
        char v[160]; snprintf(v,sizeof v,"%s", r8r(c,z));
        emit_alu(o,y,v); return;
    }

    /* x==3 */
    if (z==0) cg_fail(in);                  /* RET cc (control flow) */
    if (z==1){
        if (q==0){ char v[40]; snprintf(v,sizeof v,"sms_read16(s->sp)");
                   fprintf(o,"        %s s->sp = (uint16_t)(s->sp + 2);\n", rp2w(c,p,v)); return; }
        if (p==1){ fprintf(o,"        { uint8_t t;"
                     " t=s->b;s->b=s->b_;s->b_=t; t=s->c;s->c=s->c_;s->c_=t;"
                     " t=s->d;s->d=s->d_;s->d_=t; t=s->e;s->e=s->e_;s->e_=t;"
                     " t=s->h;s->h=s->h_;s->h_=t; t=s->l;s->l=s->l_;s->l_=t; }\n"); return; }
        if (p==3){ fprintf(o,"        s->sp = %s;\n", c->idx ? c->idx : "z80_hl(s)"); return; }
        cg_fail(in);                        /* p0 RET, p2 JP (HL): control flow */
    }
    if (z==2) cg_fail(in);                  /* JP cc */
    if (z==3){
        if (y==0 || y==1) cg_fail(in);      /* JP nn / CB prefix */
        if (y==2){ fprintf(o,"        sms_io_out(0x%02X, s->a);\n", (uint8_t)in->imm); return; }
        if (y==3){ fprintf(o,"        s->a = sms_io_in(0x%02X);\n", (uint8_t)in->imm); return; }
        if (y==4){ const char *hl = c->idx ? c->idx : "z80_hl(s)";
                   fprintf(o,"        { uint16_t t = sms_read16(s->sp); sms_write16(s->sp, %s); %s s->wz = t; }\n",
                           hl, rpw(c,2,"t")); return; }
        if (y==5){ fprintf(o,"        { uint8_t t; t=s->d;s->d=s->h;s->h=t; t=s->e;s->e=s->l;s->l=t; }\n"); return; }
        if (y==6){ fprintf(o,"        s->iff1 = s->iff2 = false;\n"); return; }
        fprintf(o,"        s->iff1 = s->iff2 = true; s->ei_block = 1;\n"); return;   /* y==7 EI (1-insn IRQ delay) */
    }
    if (z==4) cg_fail(in);                  /* CALL cc */
    if (z==5){
        if (q==0){ fprintf(o,"        s->sp = (uint16_t)(s->sp - 2); sms_write16(s->sp, %s);\n", rp2r(c,p)); return; }
        cg_fail(in);                        /* CALL nn / DD/ED/FD prefix */
    }
    if (z==6){ char v[32]; snprintf(v,sizeof v,"0x%02X", (uint8_t)in->imm); emit_alu(o,y,v); return; }
    cg_fail(in);                            /* z==7 RST: control flow */
}

/* ---- CB group ---- */
static void emit_cb(FILE *o, const Z80Insn *in){
    uint8_t op=in->opcode; int x=op>>6, y=(op>>3)&7, z=op&7;
    OpCtx c = {NULL,false,0};
    if (z==6) fprintf(o,"        uint16_t ea = z80_hl(s);\n");
    static const char *R[8] = {"z80_rlc","z80_rrc","z80_rl","z80_rr","z80_sla","z80_sra","z80_sll","z80_srl"};
    if (x==0){ char v[160]; snprintf(v,sizeof v,"%s(s, %s)", R[y], r8r(&c,z));
               fprintf(o,"        %s\n", r8w(&c,z,v)); }
    else if (x==1){
        if (z==6) fprintf(o,"        z80_bit(s, %d, sms_read8(ea), (uint8_t)(z80_hl(s) >> 8));\n", y);
        else      fprintf(o,"        z80_bit(s, %d, %s, %s);\n", y, RN8[z], RN8[z]);
    }
    else if (x==2){ char v[160]; snprintf(v,sizeof v,"(uint8_t)(%s & ~(1u << %d))", r8r(&c,z), y);
                    fprintf(o,"        %s\n", r8w(&c,z,v)); }
    else { char v[160]; snprintf(v,sizeof v,"(uint8_t)(%s | (1u << %d))", r8r(&c,z), y);
           fprintf(o,"        %s\n", r8w(&c,z,v)); }
}

/* ---- DDCB / FDCB group: op on (IX+d)/(IY+d), undocumented register copy ---- */
static void emit_ddcb(FILE *o, const Z80Insn *in, const char *idx){
    uint8_t op=in->opcode; int x=op>>6, y=(op>>3)&7, z=op&7;
    fprintf(o,"        uint16_t ea = (uint16_t)(%s + (%d));\n", idx, in->disp);
    fprintf(o,"        uint8_t v = sms_read8(ea);\n");
    if (x==1){ fprintf(o,"        z80_bit(s, %d, v, (uint8_t)(ea >> 8));\n", y); return; }
    static const char *R[8] = {"z80_rlc","z80_rrc","z80_rl","z80_rr","z80_sla","z80_sra","z80_sll","z80_srl"};
    if (x==0)      fprintf(o,"        uint8_t r = %s(s, v);\n", R[y]);
    else if (x==2) fprintf(o,"        uint8_t r = (uint8_t)(v & ~(1u << %d));\n", y);
    else           fprintf(o,"        uint8_t r = (uint8_t)(v | (1u << %d));\n", y);
    fprintf(o,"        sms_write8(ea, r);\n");
    if (z!=6) fprintf(o,"        %s = r;\n", RN8[z]);   /* undoc: also store to reg z */
}

/* ---- ED block ops (LDI..OTDR), one body emitter for all 16 ---- */
static void emit_block_body(FILE *o, uint8_t op, const char *ind){
    int grp = op & 3;             /* 0 LD, 1 CP, 2 IN, 3 OUT */
    bool dec = (op & 0x08) != 0;
    const char *d = dec ? "- 1" : "+ 1";
    if (grp==0){
        fprintf(o,"%s{ uint8_t v = sms_read8(z80_hl(s)); sms_write8(z80_de(s), v);\n", ind);
        fprintf(o,"%s  z80_set_de(s, (uint16_t)(z80_de(s) %s)); z80_set_hl(s, (uint16_t)(z80_hl(s) %s));\n", ind, d, d);
        fprintf(o,"%s  z80_set_bc(s, (uint16_t)(z80_bc(s) - 1));\n", ind);
        fprintf(o,"%s  uint8_t n = (uint8_t)(s->a + v);\n", ind);
        fprintf(o,"%s  s->f = (uint8_t)((s->f & (Z80_FLAG_C|Z80_FLAG_Z|Z80_FLAG_S)) | (z80_bc(s)!=0?Z80_FLAG_P:0) | (n & 0x08) | ((n & 0x02)?Z80_FLAG_Y:0)); }\n", ind);
    } else if (grp==1){
        fprintf(o,"%s{ uint8_t v = sms_read8(z80_hl(s)); uint8_t r = (uint8_t)(s->a - v);\n", ind);
        fprintf(o,"%s  z80_set_hl(s, (uint16_t)(z80_hl(s) %s)); z80_set_bc(s, (uint16_t)(z80_bc(s) - 1));\n", ind, d);
        fprintf(o,"%s  uint8_t hc = ((s->a & 0x0F) < (v & 0x0F)) ? 1u : 0u;\n", ind);
        fprintf(o,"%s  uint8_t n = (uint8_t)(r - hc);\n", ind);
        fprintf(o,"%s  s->f = (uint8_t)((s->f & Z80_FLAG_C) | Z80_FLAG_N | (r & 0x80) | (r==0?Z80_FLAG_Z:0) | (hc?Z80_FLAG_H:0) | (z80_bc(s)!=0?Z80_FLAG_P:0) | (n & 0x08) | ((n & 0x02)?Z80_FLAG_Y:0)); }\n", ind);
    } else if (grp==2){
        const char *cd = dec ? "- 1" : "+ 1";
        fprintf(o,"%s{ uint8_t v = sms_io_in(s->c); sms_write8(z80_hl(s), v);\n", ind);
        fprintf(o,"%s  s->b = (uint8_t)(s->b - 1); z80_set_hl(s, (uint16_t)(z80_hl(s) %s));\n", ind, d);
        fprintf(o,"%s  uint16_t k = (uint16_t)v + (uint16_t)((uint8_t)(s->c %s));\n", ind, cd);
        fprintf(o,"%s  s->f = (uint8_t)(z80_szxy(s->b) | (v & 0x80 ? Z80_FLAG_N:0) | (k > 0xFF ? (Z80_FLAG_H|Z80_FLAG_C):0) | (z80_parity8((uint8_t)((k & 7) ^ s->b)) ? Z80_FLAG_P:0)); }\n", ind);
    } else {
        fprintf(o,"%s{ uint8_t v = sms_read8(z80_hl(s)); s->b = (uint8_t)(s->b - 1);\n", ind);
        fprintf(o,"%s  sms_io_out(s->c, v); z80_set_hl(s, (uint16_t)(z80_hl(s) %s));\n", ind, d);
        fprintf(o,"%s  uint16_t k = (uint16_t)v + (uint16_t)s->l;\n", ind);
        fprintf(o,"%s  s->f = (uint8_t)(z80_szxy(s->b) | (v & 0x80 ? Z80_FLAG_N:0) | (k > 0xFF ? (Z80_FLAG_H|Z80_FLAG_C):0) | (z80_parity8((uint8_t)((k & 7) ^ s->b)) ? Z80_FLAG_P:0)); }\n", ind);
    }
}
static void emit_block(FILE *o, uint8_t op){
    int grp = op & 3; bool rep = (op & 0x10) != 0;
    if (!rep){ emit_block_body(o, op, "        "); return; }
    const char *contc = (grp==0) ? "z80_bc(s) != 0"
                      : (grp==1) ? "z80_bc(s) != 0 && !(s->f & Z80_FLAG_Z)"
                                 : "s->b != 0";
    /* Repeating block ops are INTERRUPTIBLE per iteration on real Z80: the CPU
     * runs one iteration, accounts its cycles, and accepts a pending interrupt
     * between iterations (re-executing the opcode afterwards). Tick per iteration
     * (21 cyc continuing / 16 last) so the VDP advances and IRQs are sampled
     * mid-op exactly like the interpreter — otherwise a long LDIR/OTIR with
     * interrupts enabled defers every VBlank to after it and the timeline
     * diverges from the oracle. */
    fprintf(o,"        do {\n");
    emit_block_body(o, op, "            ");
    /* post-body tick: this iteration's effect already ran (see sms_tick_post) */
    fprintf(o,"            sms_tick_post((%s) ? 21 : 16);\n", contc);
    fprintf(o,"        } while (%s);\n", contc);
}

/* ---- ED group ---- */
static void emit_ed(FILE *o, const Z80Insn *in){
    uint8_t op = in->opcode;
    OpCtx c0 = {NULL,false,0};
    /* IN r,(C) / IN (C) */
    if ((op&0xC7)==0x40){ int r=(op>>3)&7;
        fprintf(o,"        { uint8_t v = sms_io_in(s->c); ");
        if (r!=6) fprintf(o,"%s = v; ", RN8[r]);
        fprintf(o,"s->f = (uint8_t)((s->f & Z80_FLAG_C) | z80_szxy(v) | (z80_parity8(v)?Z80_FLAG_P:0)); }\n");
        return; }
    /* OUT (C),r / OUT (C),0 */
    if ((op&0xC7)==0x41){ int r=(op>>3)&7;
        fprintf(o,"        sms_io_out(s->c, %s);\n", r==6 ? "0" : RN8[r]); return; }
    /* SBC HL,rp */
    if ((op&0xCF)==0x42){ int p=(op>>4)&3;
        fprintf(o,"        z80_set_hl(s, z80_sbc16(s, z80_hl(s), %s));\n", rpr(&c0,p)); return; }
    /* ADC HL,rp */
    if ((op&0xCF)==0x4A){ int p=(op>>4)&3;
        fprintf(o,"        z80_set_hl(s, z80_adc16(s, z80_hl(s), %s));\n", rpr(&c0,p)); return; }
    /* LD (nn),rp */
    if ((op&0xCF)==0x43){ int p=(op>>4)&3;
        fprintf(o,"        sms_write16(0x%04X, %s);\n", in->imm, rpr(&c0,p)); return; }
    /* LD rp,(nn) */
    if ((op&0xCF)==0x4B){ int p=(op>>4)&3; char v[40]; snprintf(v,sizeof v,"sms_read16(0x%04X)", in->imm);
        fprintf(o,"        %s\n", rpw(&c0,p,v)); return; }
    /* NEG */
    if ((op&0xC7)==0x44){ fprintf(o,"        z80_neg(s);\n"); return; }
    /* IM */
    if ((op&0xC7)==0x46){ int m=(op>>3)&3; int im = (m==2)?1 : (m==3)?2 : 0;
        fprintf(o,"        s->im = %d;\n", im); return; }
    switch (op){
        case 0x47: fprintf(o,"        s->i = s->a;\n"); return;
        case 0x4F: fprintf(o,"        s->r = s->a;\n"); return;
        case 0x57: fprintf(o,"        s->a = s->i; s->f = (uint8_t)((s->f & Z80_FLAG_C) | z80_szxy(s->a) | (s->iff2?Z80_FLAG_P:0));\n"); return;
        case 0x5F: fprintf(o,"        s->a = sms_test_r(s->r); s->f = (uint8_t)((s->f & Z80_FLAG_C) | z80_szxy(s->a) | (s->iff2?Z80_FLAG_P:0));\n"); return;
        case 0x67: /* RRD */
            fprintf(o,"        { uint8_t m = sms_read8(z80_hl(s)); uint8_t a = s->a;\n");
            fprintf(o,"          sms_write8(z80_hl(s), (uint8_t)((m >> 4) | (a << 4)));\n");
            fprintf(o,"          s->a = (uint8_t)((a & 0xF0) | (m & 0x0F));\n");
            fprintf(o,"          s->f = (uint8_t)((s->f & Z80_FLAG_C) | z80_szxy(s->a) | (z80_parity8(s->a)?Z80_FLAG_P:0)); }\n");
            return;
        case 0x6F: /* RLD */
            fprintf(o,"        { uint8_t m = sms_read8(z80_hl(s)); uint8_t a = s->a;\n");
            fprintf(o,"          sms_write8(z80_hl(s), (uint8_t)((m << 4) | (a & 0x0F)));\n");
            fprintf(o,"          s->a = (uint8_t)((a & 0xF0) | (m >> 4));\n");
            fprintf(o,"          s->f = (uint8_t)((s->f & Z80_FLAG_C) | z80_szxy(s->a) | (z80_parity8(s->a)?Z80_FLAG_P:0)); }\n");
            return;
        default: break;
    }
    if ((op>=0xA0&&op<=0xA3)||(op>=0xA8&&op<=0xAB)||
        (op>=0xB0&&op<=0xB3)||(op>=0xB8&&op<=0xBB)){
        emit_block(o, op); return;
    }
    /* Every remaining ED encoding is an architectural 2-byte no-op. */
    fprintf(o,"        ; /* undocumented ED no-op */\n");
}

/* ---- one non-control instruction ---- */
static void emit_op(FILE *o, const Z80Insn *in){
    if (in->is_halt){ fprintf(o,"        sms_halt();\n"); return; }
    switch (in->prefix){
        case Z80_PFX_CB:   emit_cb(o,in); break;
        case Z80_PFX_DDCB: emit_ddcb(o,in,"s->ix"); break;
        case Z80_PFX_FDCB: emit_ddcb(o,in,"s->iy"); break;
        case Z80_PFX_ED:   emit_ed(o,in); break;
        case Z80_PFX_DD:   { OpCtx c={"s->ix", in->uses_disp, in->disp}; emit_plain(o,in,&c); break; }
        case Z80_PFX_FD:   { OpCtx c={"s->iy", in->uses_disp, in->disp}; emit_plain(o,in,&c); break; }
        default:           { OpCtx c={NULL,false,0}; emit_plain(o,in,&c); break; }
    }
}

/* ---- jump target (goto for intra-function, tail call otherwise) ---- */
static void emit_jump_target(FILE *o, uint16_t T, const char *condexpr, int extra){
    if (tr_has(T)){
        if (condexpr){
            fprintf(o,"        if (%s) { ", condexpr);
            if (extra) fprintf(o,"s->cyc += %d; ", extra);
            fprintf(o,"goto L_%04X; }\n", T);
        } else {
            fprintf(o,"        goto L_%04X;\n", T);
        }
        return;
    }
    char call[512];format_native_call(call,sizeof call,T);
    if (condexpr){
        fprintf(o,"        if (%s) { ", condexpr);
        if (extra) fprintf(o,"s->cyc += %d; ", extra);
        fprintf(o,"%s return; }\n",call);
    } else {
        fprintf(o,"        %s return;\n",call);
    }
}

/* ---- call target (push return addr + C-call; pop happens at the RET) ---- */
static void emit_call_target(FILE *o, uint16_t T, uint16_t ret, const char *condexpr, int extra, uint16_t at){
    char call[512];format_native_call(call,sizeof call,T);
    /* `ld rr,cont ; push rr ; call T` where T drops its own return address: SP == pre-call SP + 2
     * after the call means T's RET consumed our pushed cont -> continue there (not a propagation). */
    char pcx[160]=""; uint16_t pc2;
    if (G_TR && trace_push_call(G_TR, at, &pc2)){
        if (tr_has(pc2)) snprintf(pcx,sizeof pcx,"if ((int16_t)(s->sp - _csp) == 2) goto L_%04X; ", pc2);
        else snprintf(pcx,sizeof pcx,"if ((int16_t)(s->sp - _csp) == 2) { call_by_address(0x%04X); return; } ", pc2);
    }
    /* Propagation guard: a well-behaved callee returns with SP exactly back to
     * its pre-push value. If it returns HIGHER (it popped its own return and
     * RET'd to an ancestor — the "abort N frames" idiom), the Z80 control flow
     * went past us, so we must propagate the return up the C call stack rather
     * than resume after the call. Each ancestor repeats the check until SP
     * matches, unwinding exactly the right number of frames. */
    if (condexpr){
        fprintf(o,"        if (%s) { s->cyc += %d; uint16_t _csp = s->sp; s->sp = (uint16_t)(s->sp - 2); sms_write16(s->sp, 0x%04X); %s %sif ((int16_t)(s->sp - _csp) > 0) return; if (s->sp != _csp) sms_call_unbalanced(0x%04X); }\n",
                condexpr, extra, ret, call, pcx, at);
    } else {
        fprintf(o,"        { uint16_t _csp = s->sp; s->sp = (uint16_t)(s->sp - 2); sms_write16(s->sp, 0x%04X); %s %sif ((int16_t)(s->sp - _csp) > 0) return; if (s->sp != _csp) sms_call_unbalanced(0x%04X); }\n", ret, call, pcx, at);
    }
}

/* ---- control flow ---- */
static void emit_cf(FILE *o, const Z80Insn *in, uint16_t addr){
    uint16_t next = (uint16_t)(addr + in->length);
    switch (in->cf){
        case Z80_CF_RET:{
            uint16_t rcont; bool rhas=false;
            bool ramb = amb_by_jp(addr) >= 0;
            if (ramb)   /* path-dependent push (G_AMB_*): a computed jump only if this path pushed */
                fprintf(o,"        if (s->sp != _ccsp_%04X) { s->sp = (uint16_t)(s->sp + 2); return; }   /* this path did not push: plain return */\n        _ccsp_%04X = 0xFFFF;\n", addr, addr);
            if (G_TR && trace_ret_jump(G_TR, addr, &rcont, &rhas)){
                /* `push target ; ... ; ret` is a computed jump, not a return */
                if (rhas && tr_has(rcont))
                    fprintf(o,"        { uint16_t _t = sms_read16(s->sp); s->sp = (uint16_t)(s->sp + 2); uint16_t _csp = (uint16_t)(s->sp + 2); call_by_address(_t); if ((int16_t)(s->sp - _csp) > 0) return; if (s->sp != _csp) sms_call_unbalanced(0x%04X); goto L_%04X; }\n", addr, rcont);
                else if (rhas)   /* continuation is a separate function entry: resume there by address */
                    fprintf(o,"        { uint16_t _t = sms_read16(s->sp); s->sp = (uint16_t)(s->sp + 2); uint16_t _csp = (uint16_t)(s->sp + 2); call_by_address(_t); if ((int16_t)(s->sp - _csp) > 0) return; if (s->sp != _csp) sms_call_unbalanced(0x%04X); call_by_address(0x%04X); return; }\n", addr, rcont);
                else if (trace_ret_jump_target(G_TR, addr, &rcont) && tr_has(rcont))
                    /* constant target = a label of this function (stack dataflow, Miracle Warriors $90E2 -> $9066) */
                    fprintf(o,"        s->sp = (uint16_t)(s->sp + 2); goto L_%04X;\n", rcont);
                else
                    fprintf(o,"        { uint16_t _t = sms_read16(s->sp); s->sp = (uint16_t)(s->sp + 2); call_by_address(_t); return; }\n");
                break;
            }
            if (in->prefix==Z80_PFX_ED) fprintf(o,"        s->iff1 = s->iff2;\n");
            fprintf(o,"        s->sp = (uint16_t)(s->sp + 2); return;\n");
            break; }
        case Z80_CF_RET_COND:{ int cc=(in->opcode>>3)&7;
            uint16_t rcont; bool rhas=false;
            if (amb_by_jp(addr) >= 0)   /* path-dependent push: plain conditional return on paths that did not push */
                fprintf(o,"        if (s->sp != _ccsp_%04X) { if (%s) { s->cyc += 6; s->sp = (uint16_t)(s->sp + 2); return; } } else if (%s) _ccsp_%04X = 0xFFFF;\n", addr, cond(cc), cond(cc), addr);
            if (G_TR && trace_ret_jump(G_TR, addr, &rcont, &rhas)){
                /* `push target ; ... ; ret cc` = conditional computed jump (see Z80_CF_RET) */
                fprintf(o,"        if (%s) { s->cyc += 6; uint16_t _t = sms_read16(s->sp); s->sp = (uint16_t)(s->sp + 2);", cond(cc));
                if (rhas && tr_has(rcont))
                    fprintf(o," uint16_t _csp = (uint16_t)(s->sp + 2); call_by_address(_t); if ((int16_t)(s->sp - _csp) > 0) return; if (s->sp != _csp) sms_call_unbalanced(0x%04X); goto L_%04X; }\n", addr, rcont);
                else if (rhas)
                    fprintf(o," uint16_t _csp = (uint16_t)(s->sp + 2); call_by_address(_t); if ((int16_t)(s->sp - _csp) > 0) return; if (s->sp != _csp) sms_call_unbalanced(0x%04X); call_by_address(0x%04X); return; }\n", addr, rcont);
                else if (trace_ret_jump_target(G_TR, addr, &rcont) && tr_has(rcont))
                    fprintf(o," goto L_%04X; }\n", rcont);
                else
                    fprintf(o," call_by_address(_t); return; }\n");
                break;
            }
            fprintf(o,"        if (%s) { s->cyc += 6; s->sp = (uint16_t)(s->sp + 2); return; }\n", cond(cc));
            break; }
        case Z80_CF_JUMP:
            if (!in->has_target){
                const char *idx = (in->prefix==Z80_PFX_DD) ? "s->ix"
                                : (in->prefix==Z80_PFX_FD) ? "s->iy" : "z80_hl(s)";
                uint16_t cont;
                if (in->opcode==0xE9 && amb_by_jp(addr) >= 0){
                    /* path-dependent push (G_AMB_*): computed call only if this path pushed */
                    fprintf(o,"        if (s->sp == _ccsp_%04X) { _ccsp_%04X = 0xFFFF;", addr, addr);
                    trace_computed_call(G_TR, addr, &cont);
                    if (tr_has(cont))
                        fprintf(o," uint16_t _csp = (uint16_t)(s->sp + 2); call_by_address(%s); if ((int16_t)(s->sp - _csp) > 0) return; if (s->sp != _csp) sms_call_unbalanced(0x%04X); goto L_%04X; }\n", idx, addr, cont);
                    else
                        fprintf(o," uint16_t _csp = (uint16_t)(s->sp + 2); call_by_address(%s); if ((int16_t)(s->sp - _csp) > 0) return; if (s->sp != _csp) sms_call_unbalanced(0x%04X); call_by_address(0x%04X); return; }\n", idx, addr, cont);
                    fprintf(o,"        else { call_by_address(%s); return; }   /* this path did not push: tail jump */\n", idx);
                }
                else if (in->opcode==0xE9 && G_TR && trace_computed_call(G_TR, addr, &cont) && tr_has(cont))
                    /* computed call: one return (cont) was pushed before jp(hl);
                     * expected post-return SP is the current SP + 2. If higher,
                     * the callee RET'd past us — propagate (see emit_call_target). */
                    fprintf(o,"        { uint16_t _csp = (uint16_t)(s->sp + 2); call_by_address(%s); if ((int16_t)(s->sp - _csp) > 0) return; if (s->sp != _csp) sms_call_unbalanced(0x%04X); goto L_%04X; }\n", idx, addr, cont);
                else if (in->opcode==0xE9 && G_TR && trace_computed_call(G_TR, addr, &cont))
                    /* the pushed continuation is a separate function entry (Golvellius `ld de,$0429 ;
                     * push de ; jp (hl)`, $0429 = `ld sp,$DFF0 ; jp $2749`): resume there by address.
                     * A plain tail jump would drop it and the callee's RET would unwind the C stack. */
                    fprintf(o,"        { uint16_t _csp = (uint16_t)(s->sp + 2); call_by_address(%s); if ((int16_t)(s->sp - _csp) > 0) return; if (s->sp != _csp) sms_call_unbalanced(0x%04X); call_by_address(0x%04X); return; }\n", idx, addr, cont);
                else
                    fprintf(o,"        call_by_address(%s); return;\n", idx);            /* tail jump */
            } else {
                uint16_t jcont;
                if (G_TR && !tr_has(in->target) && trace_computed_call(G_TR, addr, &jcont) && !tr_has(jcont)){
                    char callbuf[128]; format_native_call(callbuf, sizeof callbuf, in->target);   /* continuation = separate entry */
                    fprintf(o,"        { uint16_t _csp = (uint16_t)(s->sp + 2); %s if ((int16_t)(s->sp - _csp) > 0) return; if (s->sp != _csp) sms_call_unbalanced(0x%04X); call_by_address(0x%04X); return; }\n", callbuf, addr, jcont);
                } else
                if (G_TR && trace_computed_call(G_TR, addr, &jcont) && tr_has(jcont)){
                    /* `ld rr,cont ; push rr ; jp T`: a call to T whose `ret` resumes at
                     * cont. Same contract as the computed-call form above. */
                    char callbuf[128]; format_native_call(callbuf, sizeof callbuf, in->target);
                    fprintf(o,"        { uint16_t _csp = (uint16_t)(s->sp + 2); %s if ((int16_t)(s->sp - _csp) > 0) return; if (s->sp != _csp) sms_call_unbalanced(0x%04X); goto L_%04X; }\n", callbuf, addr, jcont);
                } else if (G_TR && trace_trampoline_call(G_TR, addr, &jcont) && tr_has(jcont)){
                    /* `ld rr,cont ; jp T` with `push rr` at T: T pushes cont itself, so a
                     * normal return leaves SP exactly where it is now. */
                    char callbuf[128]; format_native_call(callbuf, sizeof callbuf, in->target);
                    fprintf(o,"        { uint16_t _csp = s->sp; %s if ((int16_t)(s->sp - _csp) > 0) return; if (s->sp != _csp) sms_call_unbalanced(0x%04X); goto L_%04X; }\n", callbuf, addr, jcont);
                } else if (G_TR && trace_tail_jump_cont(G_TR, addr, &jcont)){
                    /* own continuation pushed in another block (stack dataflow): call T, resume there */
                    char callbuf[128]; format_native_call(callbuf, sizeof callbuf, in->target);
                    if (tr_has(jcont)) fprintf(o,"        { uint16_t _csp = (uint16_t)(s->sp + 2); %s if ((int16_t)(s->sp - _csp) > 0) return; if (s->sp != _csp) sms_call_unbalanced(0x%04X); goto L_%04X; }\n", callbuf, addr, jcont);
                    else fprintf(o,"        { uint16_t _csp = (uint16_t)(s->sp + 2); %s if ((int16_t)(s->sp - _csp) > 0) return; if (s->sp != _csp) sms_call_unbalanced(0x%04X); call_by_address(0x%04X); return; }\n", callbuf, addr, jcont);
                } else emit_jump_target(o, in->target, NULL, 0);
            }
            break;
        case Z80_CF_JUMP_COND:{
            const char *cx; int cextra;
            if (in->prefix==Z80_PFX_NONE && in->opcode==0x10){   /* DJNZ */
                fprintf(o,"        s->b = (uint8_t)(s->b - 1);\n");
                cx="s->b != 0"; cextra=5;
            } else if (in->prefix==Z80_PFX_NONE && (in->opcode&0xE7)==0x20){ /* JR cc */
                cx=cond((in->opcode>>3)&3); cextra=5;
            } else {                                             /* JP cc */
                cx=cond((in->opcode>>3)&7); cextra=0;
            }
            uint16_t jc;
            if (in->has_target && !tr_has(in->target) && G_TR && trace_computed_call(G_TR, addr, &jc) && tr_has(jc)){
                /* `ld rr,cont ; push rr ; ... ; jp cc,T` (T external): when taken, a call to T whose
                 * `ret` resumes at cont (same contract as the unconditional form). */
                char callbuf[128]; format_native_call(callbuf, sizeof callbuf, in->target);
                fprintf(o,"        if (%s) { ", cx);
                if (cextra) fprintf(o,"s->cyc += %d; ", cextra);
                fprintf(o,"uint16_t _csp = (uint16_t)(s->sp + 2); %s if ((int16_t)(s->sp - _csp) > 0) return; if (s->sp != _csp) sms_call_unbalanced(0x%04X); goto L_%04X; }\n", callbuf, addr, jc);
            } else if (in->has_target && G_TR && trace_tail_jump_cont(G_TR, addr, &jc)){
                /* own continuation pushed in another block (stack dataflow): when taken, call T */
                char callbuf[128]; format_native_call(callbuf, sizeof callbuf, in->target);
                fprintf(o,"        if (%s) { ", cx);
                if (cextra) fprintf(o,"s->cyc += %d; ", cextra);
                if (tr_has(jc)) fprintf(o,"uint16_t _csp = (uint16_t)(s->sp + 2); %s if ((int16_t)(s->sp - _csp) > 0) return; if (s->sp != _csp) sms_call_unbalanced(0x%04X); goto L_%04X; }\n", callbuf, addr, jc);
                else fprintf(o,"uint16_t _csp = (uint16_t)(s->sp + 2); %s if ((int16_t)(s->sp - _csp) > 0) return; if (s->sp != _csp) sms_call_unbalanced(0x%04X); call_by_address(0x%04X); return; }\n", callbuf, addr, jc);
            } else
                emit_jump_target(o, in->target, cx, cextra);
            break; }
        case Z80_CF_CALL:
            emit_call_target(o, in->target, next, NULL, 0, addr);
            break;
        case Z80_CF_CALL_COND:{ int cc=(in->opcode>>3)&7;
            emit_call_target(o, in->target, next, cond(cc), 7, addr);
            break; }
        default: break;
    }
}

/* Register-only instructions can run together when their entire cost fits
 * before the next host event. Exclude memory, I/O, prefixes (including R
 * reads), EI/DI, HALT and transfers. The original instruction path remains
 * authoritative at a deadline and after EI. */
static bool span_register_op(const Z80Insn *in){
    if(in->prefix!=Z80_PFX_NONE || in->cf!=Z80_CF_NONE || in->is_halt || in->illegal)return false;
    int op=in->opcode,x=op>>6,y=(op>>3)&7,z=op&7;
    if(x==0){
        if(z==0)return op==0x00 || op==0x08;
        if(z==1 || z==3 || z==7)return true;
        if(z==4 || z==5 || z==6)return y!=6;
        return false;
    }
    if(x==1)return y!=6 && z!=6;
    if(x==2)return z!=6;
    return z==6 || op==0xd9 || op==0xeb || op==0xf9;
}

static int register_span_end(const TraceResult *tr,int k,const uint16_t *lbl,int nlbl){
    int end=k;
    for(int j=k;j<tr->insn_count && j<k+8;j++){
        if(!span_register_op(&tr->insns[j].insn))break;
        if(j>k){
            if(tr->insns[j].addr!=tr->insns[j-1].addr+tr->insns[j-1].insn.length)break;
            bool entry=false;
            for(int l=0;l<nlbl;l++)if(lbl[l]==tr->insns[j].addr){entry=true;break;}
            if(entry)break;
        }
        end=j;
    }
    return end;
}

/* ---- one function ---- */
static void emit_function(FILE *o, const SmsRom *rom, const FuncEntry *fe,
                          uint16_t *ents, int nent){
    TraceResult tr;
    int visible=ff_visible_entries(G_FL,fe->addr,fe->bank,ents,nent);
    trace_function(rom, fe->addr, fe->bank, ents, visible, &tr);
    G_TR = &tr;

    /* labels: any jump target that lands inside this function body */
    uint16_t *lbl = (uint16_t*)malloc((size_t)(tr.insn_count>0?tr.insn_count:1)*sizeof(uint16_t)+sizeof(uint16_t)
                                      + 2u*64u*sizeof(uint16_t));   /* + [insn_hooks] addr/resume labels */
    int nlbl=0;
    for (int k=0;k<tr.insn_count;k++){
        const Z80Insn *in=&tr.insns[k].insn;
        uint16_t lt; bool have=false;
        if (in->cf==Z80_CF_JUMP && in->has_target && (trace_computed_call(&tr, tr.insns[k].addr, &lt) || trace_trampoline_call(&tr, tr.insns[k].addr, &lt)) && tr_has(lt)) have=true;   /* push-cont / trampoline + jp T: continuation label */
        else if (in->cf==Z80_CF_JUMP_COND && in->has_target && !tr_has(in->target) && trace_computed_call(&tr, tr.insns[k].addr, &lt) && tr_has(lt)) have=true;   /* push-cont + jp cc,T (external): continuation label */
        else if ((in->cf==Z80_CF_JUMP || in->cf==Z80_CF_JUMP_COND) && in->has_target && !tr_has(in->target) && trace_tail_jump_cont(&tr, tr.insns[k].addr, &lt)) have=true;   /* own continuation (dataflow) */
        else if ((in->cf==Z80_CF_JUMP || in->cf==Z80_CF_JUMP_COND) && in->has_target){ lt=in->target; have=true; }
        else if (in->cf==Z80_CF_JUMP && !in->has_target && in->opcode==0xE9 &&
                 trace_computed_call(&tr, tr.insns[k].addr, &lt)) have=true;   /* computed-call continuation */
        else if (in->cf==Z80_CF_RET || in->cf==Z80_CF_RET_COND){ bool hc=false; if (trace_ret_jump(&tr, tr.insns[k].addr, &lt, &hc) && hc) have=true;   /* push cont + push target + ret */
            else if (trace_ret_jump_target(&tr, tr.insns[k].addr, &lt)) have=true; }   /* constant target in this function: goto */
        else if ((in->cf==Z80_CF_CALL || in->cf==Z80_CF_CALL_COND) && in->has_target && trace_push_call(&tr, tr.insns[k].addr, &lt)) have=true;   /* push cont + call F (F pops its own return) */
        if (have && tr_has(lt)){
            bool seen=false; for (int j=0;j<nlbl;j++) if (lbl[j]==lt){ seen=true; break; }
            if (!seen) lbl[nlbl++]=lt;
        }
    }

    /* Fall-through gaps: instructions are emitted in address order, so an instruction whose
     * successor (addr+len) is NOT the next emitted instruction would silently run on into the
     * wrong code. That happens when the trace holds overlapping decodes (a jump target inside an
     * instruction, e.g. from data decoded as code: Golvellius `$38AB ld hl,$3972` ran on into
     * `$38AC ld (hl),d`) or stops early (data / illegal bytes after it). The emitter then jumps
     * to the real successor explicitly (fallthrough_gap below); its label is made here. */
    for (int k=0;k<tr.insn_count;k++){
        uint16_t nx;
        if (!fallthrough_gap(&tr, k, &nx) || !tr_has(nx)) continue;
        bool seen=false; for (int j=0;j<nlbl;j++) if (lbl[j]==nx){ seen=true; break; }
        if (!seen) lbl[nlbl++]=nx;
    }

    /* [insn_hooks]: the hooked instruction and its resume point are labels, so native spans
     * never fuse across them and the hook's goto resolves. */
    for (int k=0;k<tr.insn_count;k++){
        int h = insn_hook_at(tr.insns[k].addr, fe->bank);
        if (h < 0) continue;
        uint16_t ad[2] = { tr.insns[k].addr, G_CFG->ih_resume[h] };
        for (int q=0;q<2;q++){
            if (!tr_has(ad[q])) continue;
            bool seen=false; for (int j=0;j<nlbl;j++) if (lbl[j]==ad[q]){ seen=true; break; }
            if (!seen) lbl[nlbl++]=ad[q];
        }
    }

    /* Path-dependent push-continuations (see G_AMB_PUSH). jp (hl): runtime-checked; other
     * forms (jp T / jp cc,T with a pushed continuation) are only reported for now. */
    G_NAMB = 0;
    for (int k=0;k<tr.insn_count;k++){
        const Z80Insn *in=&tr.insns[k].insn; uint16_t a=tr.insns[k].addr, ct, pa;
        bool is_rj = (in->cf==Z80_CF_RET || in->cf==Z80_CF_RET_COND) && trace_ret_jump_push(&tr, a, &pa);
        if (is_rj) ct = 0;
        else if (!((in->cf==Z80_CF_JUMP || in->cf==Z80_CF_JUMP_COND) && trace_computed_call_push(&tr, a, &ct, &pa))) continue;
        bool is_cc = is_rj || (in->cf==Z80_CF_JUMP && !in->has_target && in->opcode==0xE9);
        if (!is_cc && !(in->has_target && !tr_has(in->target))) continue;   /* internal jump: continuation unused */
        /* ambiguous = a label in (push, jump] that is entered from OUTSIDE [push, jump] (or from an
         * unknown source, e.g. a continuation label): that path reached the jump without the push. */
        bool amb=false;
        for (int j=0;j<nlbl && !amb;j++){
            if (!(lbl[j] > pa && lbl[j] <= a)) continue;
            bool inside_only=true, any=false;
            for (int q=0;q<tr.insn_count;q++){
                const Z80Insn *jq=&tr.insns[q].insn;
                if (!((jq->cf==Z80_CF_JUMP || jq->cf==Z80_CF_JUMP_COND) && jq->has_target && jq->target==lbl[j])) continue;
                any=true;
                if (tr.insns[q].addr < pa || tr.insns[q].addr > a) inside_only=false;
            }
            if (!any || !inside_only) amb=true;
        }
        if (!amb) continue;
        if (is_cc){
            if (G_NAMB < MAX_AMB){ G_AMB_PUSH[G_NAMB]=pa; G_AMB_JP[G_NAMB]=a; G_NAMB++; }
        } else
            fprintf(stderr,"[SmsRecomp] WARNING: path-dependent push-continuation (push $%04X, jump $%04X, cont $%04X) in %s not handled\n", pa, a, ct, fe->name);
    }

    /* Execution must begin at the ENTRY address. Instructions are emitted in
     * address order, so when the trace contains code below the entry (backward
     * jumps, or the tracer following a jump into lower memory), the first
     * emitted statement is NOT the entry. Jump to the entry label in that case;
     * also force the entry label so the goto resolves. */
    bool need_entry_jump = (tr.insn_count > 0 && tr.insns[0].addr != fe->addr);
    if (need_entry_jump){
        bool seen=false; for (int j=0;j<nlbl;j++) if (lbl[j]==fe->addr){ seen=true; break; }
        if (!seen) lbl[nlbl++]=fe->addr;
    }

    fprintf(o,"void %s(void){\n    Z80State *s = &g_z80; (void)s;\n", fe->name);
    for (int i=0;i<G_NAMB;i++) fprintf(o,"    uint16_t _ccsp_%04X = 0xFFFF;\n", G_AMB_JP[i]);
    fprintf(o,"    sms_enter(0x%04X);\n", fe->addr);
    if (tr.truncated)
        fprintf(o,"    /* NOTE: trace truncated (hit unmapped/illegal); body covers the\n"
                  "       statically decodable portion. Runtime resolves the rest. */\n");
    if (need_entry_jump)
        fprintf(o,"    goto L_%04X;   /* enter at the function's entry address */\n", fe->addr);

    /* Track slot banks in address order so direct CALL/JP targets resolve under
     * the right bank (mirrors the finder's discovery). */
    BankState bs; bankstate_init(&bs, fe->addr, fe->bank); G_BS = &bs;

    int span_end=-1;
    for (int k=0;k<tr.insn_count;k++){
        bankstate_step(&bs, &tr.insns[k], k>0 ? &tr.insns[k-1] : NULL);
        uint16_t a=tr.insns[k].addr; const Z80Insn *in=&tr.insns[k].insn;
        bool islbl=false; for (int j=0;j<nlbl;j++) if (lbl[j]==a){ islbl=true; break; }
        if (islbl) fprintf(o,"L_%04X:\n", a);
        {   int h = insn_hook_at(a, fe->bank);
            if (h >= 0){
                uint16_t rs = G_CFG->ih_resume[h];
                if (h < GC_MAX_IH) G_IH_USED[h]++;
                /* hook result: 0 = run the original instruction, 1 = continue at `resume`,
                   2 = return from this function now (the hook did the RET itself, e.g. it ran a
                   driver whose RET popped this function's return address) */
                if (tr_has(rs)) fprintf(o,"    { int _ih = %s(); if (_ih == 2) return; if (_ih) goto L_%04X; }   /* [insn_hooks] */\n", G_CFG->ih_func[h], rs);
                else            fprintf(o,"    { int _ih = %s(); if (_ih == 2) return; if (_ih) { call_by_address(0x%04X); return; } }   /* [insn_hooks] */\n", G_CFG->ih_func[h], rs);
            }
        }
        if(k>span_end){
            int end=register_span_end(&tr,k,lbl,nlbl);
            if(end>k){
                int cost=0;
                for(int j=k;j<=end;j++)cost+=cyc_base(&tr.insns[j].insn);
                fprintf(o,"#ifdef SMS_NATIVE_SPANS\n"
                          "    if (!s->ei_block && s->cyc < g_sync_deadline && %d <= g_sync_deadline - s->cyc) {\n",cost);
                for(int j=k;j<=end;j++){
                    fprintf(o,"        { /* %04X %s */\n",tr.insns[j].addr,tr.insns[j].insn.text);
                    emit_op(o,&tr.insns[j].insn);
                    emit_push_tag(o,tr.insns[j].addr);
                    fprintf(o,"        }\n");
                }
                fprintf(o,"        s->r = (uint8_t)((s->r & 0x80) | ((s->r + %d) & 0x7f));\n"
                          "        s->cyc += %d;\n    } else\n#endif\n    {\n",end-k+1,cost);
                span_end=end;
            }
        }
        fprintf(o,"    /* %04X  %s */\n", a, in->text);
        bool observed=in->cf!=Z80_CF_NONE || in->is_halt || in->opcode==0xdb || in->opcode==0xd3 ||
            (in->prefix==Z80_PFX_ED && (((in->opcode&0xc7)==0x40) || ((in->opcode&0xc7)==0x41) || ((in->opcode&0xe4)==0xa0)));
        fprintf(o,"    %s(0x%04X);\n",observed?"SMS_PC_CONTROL":"SMS_PC", a);
        /* R (memory-refresh) auto-increment: +1 per M1 opcode fetch; a prefix
         * byte (CB/ED/DD/FD, incl. DDCB/FDCB) adds one more M1. Matches superzazu
         * inc_r. R only affects LD A,R reads (used by some games for PRNG). */
        fprintf(o,"    s->r = (uint8_t)((s->r & 0x80) | ((s->r + %d) & 0x7f));\n",
                in->prefix == Z80_PFX_NONE ? 1 : 2);
        int base=cyc_base(in);
        if (base>0) fprintf(o,"    sms_tick(%d);\n", base);
        if (in->cf==Z80_CF_NONE){
            fprintf(o,"    {\n");
            emit_op(o,in);
            emit_push_tag(o,a);
            fprintf(o,"    }\n");
            if (z80_is_blockio_single(in) && !tr_has((uint16_t)(a+in->length)))   /* run continues in the next entry */
                fprintf(o,"    call_by_address(0x%04X); return;\n", (uint16_t)(a+in->length));
        } else {
            emit_cf(o,in,a);
        }
        if(k==span_end)fprintf(o,"    } /* instruction-boundary fallback */\n");
        {   uint16_t nx;    /* after the span close, so both span paths take it */
            if (fallthrough_gap(&tr, k, &nx)){
                G_GAPS++;
                if (getenv("SMSREC_GAP_LOG")) fprintf(stderr,"[gap] %s: %04X %s -> %04X%s\n", fe->name, a, in->text, nx, tr_has(nx) ? "" : " (not in trace)");
                if (tr_has(nx)) fprintf(o,"    goto L_%04X;   /* fall-through gap: the next emitted instruction is not $%04X */\n", nx, nx);
                else            fprintf(o,"    call_by_address(0x%04X); return;   /* fall-through gap: $%04X is not in this trace */\n", nx, nx);
            }
        }
    }
    fprintf(o,"}\n\n");
    G_BS = NULL;
    G_NAMB = 0;

    free(lbl);
    trace_free(&tr);
    G_TR = NULL;
}

/* ---- file writers ---- */
static void write_funcs_header(const char *path, const char *pfx, const FuncList *fl){
    FILE *h=fopen(path,"w");
    if (!h){ fprintf(stderr,"[cg_emit] cannot write %s\n", path); exit(1); }
    fprintf(h,
        "/* %s_funcs.h - GENERATED by SmsRecomp. DO NOT EDIT (PRINCIPLES #19).\n"
        " * Prototypes for every recompiled function. call_by_address() (defined\n"
        " * in %s_dispatch.c) and the timing/IO surface come from sms_runtime.h. */\n"
        "#pragma once\n"
        "#define SMS_GENERATED_NATIVE_PC 1\n"
        "#include \"sms_runtime.h\"\n"
        "#include \"z80_ops.h\"\n"
        "#ifndef SMS_PC_CONTROL\n#define SMS_PC_CONTROL(a) SMS_PC(a)\n#endif\n"
        "#ifdef SMS_NATIVE_DISPATCH\n"
        "#define SMS_CALL_BANKED(a,b,f) do { if(sms_slot_bank(a)==(b)) f(); else call_by_address(a); } while(0)\n"
        "#else\n#define SMS_CALL_BANKED(a,b,f) call_by_address(a)\n#endif\n"
        "uint8_t sms_test_r(uint8_t real);       /* runner: LD A,R value (identity unless SMS_FIXED_R test mode) */\n"
        "void sms_call_unbalanced(uint16_t at);   /* runner: CALL returned with SP below pre-call (diagnostic) */\n\n", pfx, pfx);
    for (int i=0;i<fl->count;i++)
        if (fl->items[i].is_entry)
            fprintf(h,"void %s(void);\n", fl->items[i].name);
    fclose(h);
}

static void write_dispatch(const char *path, const char *pfx, const FuncList *fl){
    FILE *d=fopen(path,"w");
    if (!d){ fprintf(stderr,"[cg_emit] cannot write %s\n", path); exit(1); }
    fprintf(d,
        "/* %s_dispatch.c - GENERATED by SmsRecomp. DO NOT EDIT (PRINCIPLES #19).\n"
        " * Resolves a Z80 address to its recompiled function, bank-aware: an\n"
        " * address with multiple bank variants switches on the runtime bank in\n"
        " * its slot (sms_slot_bank). On an unresolved target the runner's\n"
        " * sms_dispatch_miss() logs it (PRINCIPLES #13a). */\n"
        "#include \"%s_funcs.h\"\n\n"
        "void call_by_address(uint16_t addr){\n    switch (addr){\n", pfx, pfx);
    uint8_t *seen=(uint8_t*)calloc(0x10000,1);
    for (int i=0;i<fl->count;i++){
        if (!fl->items[i].is_entry) continue;
        uint16_t a=fl->items[i].addr;
        if (seen[a]) continue;
        seen[a]=1;
        /* gather all bank variants at this address */
        int vidx[64]; int nv=0;
        for (int j=0;j<fl->count && nv<64;j++)
            if (fl->items[j].is_entry && fl->items[j].addr==a) vidx[nv++]=j;
        if (nv == 1 && a < 0x0400){
            fprintf(d,"    case 0x%04X: %s(); return;\n", a, fl->items[vidx[0]].name);
        } else if(nv==1){
            int b=fl->items[vidx[0]].bank;
            fprintf(d,"    case 0x%04X: if(sms_slot_bank(0x%04X)==%d){ %s(); return; } break;\n",
                a,a,b>=0?b:(a>>14),fl->items[vidx[0]].name);
        } else {
            /* runtime bank for a variant: explicit bank, or the slot's default
             * (slot index) for a fixed (-1) entry. */
            fprintf(d,"    case 0x%04X: switch (sms_slot_bank(0x%04X)){\n", a, a);
            int emitted[64]; int ne=0;
            for (int v=0; v<nv; v++){
                int b = fl->items[vidx[v]].bank;
                int rb = (b >= 0) ? b : (a >> 14);
                bool dup=false; for (int e=0;e<ne;e++) if (emitted[e]==rb){ dup=true; break; }
                if (dup) continue;
                emitted[ne++]=rb;
                fprintf(d,"        case %d: %s(); return;\n", rb, fl->items[vidx[v]].name);
            }
            fprintf(d,"        default: break;\n    } break;\n");
        }
    }
    free(seen);
    fprintf(d,"    default: break;\n    }\n    sms_dispatch_miss(addr);\n}\n");
    fclose(d);
}

static void write_layout(const char *path, const char *pfx, const GameConfig *cfg, const SmsRom *rom){
    FILE *l=fopen(path,"w");
    if (!l){ fprintf(stderr,"[cg_emit] cannot write %s\n", path); exit(1); }
    fprintf(l,
        "/* %s_layout.c - GENERATED by SmsRecomp. DO NOT EDIT (PRINCIPLES #19).\n"
        " * Per-game RAM layout (g_game_layout) from [ram_layout] in game.toml.\n"
        " * Compiled into the runner once it defines the GameLayout struct\n"
        " * (runner/game_layout.h) and SMSGG_HAVE_GAME_LAYOUT. */\n"
        "#if defined(SMSGG_HAVE_GAME_LAYOUT)\n"
        "#include \"game_layout.h\"\n"
        "const GameLayout g_game_layout = {\n", pfx);
    if (cfg->game_mode_addr     != GC_ADDR_UNSET) fprintf(l,"    .game_mode     = 0x%04X,\n", cfg->game_mode_addr);
    if (cfg->vblank_count_addr  != GC_ADDR_UNSET) fprintf(l,"    .vblank_count  = 0x%04X,\n", cfg->vblank_count_addr);
    if (cfg->player_object_addr != GC_ADDR_UNSET) fprintf(l,"    .player_object = 0x%04X,\n", cfg->player_object_addr);
    fprintf(l,"};\n#include \"game_spec.h\"\n");
    if (cfg->hook_on_post_reset[0]) fprintf(l,"extern void %s(void);\n", cfg->hook_on_post_reset);
    if (cfg->hook_on_frame_pre[0])  fprintf(l,"extern void %s(uint64_t frame);\n", cfg->hook_on_frame_pre);
    if (cfg->hook_on_frame_post[0]) fprintf(l,"extern void %s(uint64_t frame);\n", cfg->hook_on_frame_post);
    fprintf(l,"const GameSpec g_game_spec = {\n"
              " .display_name=\"%s\", .short_name=\"%s\",\n"
              " .expected_rom_crc32=0x%08Xu, .expected_rom_size=%uu,\n"
              " .platform=%s,\n",cfg->display_name[0]?cfg->display_name:pfx,pfx,rom->crc32,(unsigned)rom->size,
              cfg->platform==SMS_PLATFORM_GG?"GAME_PLATFORM_GG":"GAME_PLATFORM_SMS");
    if (cfg->hook_on_post_reset[0]) fprintf(l," .on_post_reset=%s,\n", cfg->hook_on_post_reset);
    if (cfg->hook_on_frame_pre[0])  fprintf(l," .on_frame_pre=%s,\n", cfg->hook_on_frame_pre);
    if (cfg->hook_on_frame_post[0]) fprintf(l," .on_frame_post=%s,\n", cfg->hook_on_frame_post);
    fprintf(l,"};\n#endif\n");
    fclose(l);
}

void cg_emit(const SmsRom *rom, const FuncList *fl, const GameConfig *cfg, const char *out_dir){
    G_FL = fl;
    CG_MKDIR(out_dir);   /* best-effort; generated/ usually already exists */

    const char *pfx = cfg->output_prefix;
    char path[600];

    int n = fl->count;
    uint16_t *ents=(uint16_t*)malloc((size_t)(n>0?n:1)*sizeof(uint16_t));

    snprintf(path,sizeof path,"%s/%s_funcs.h", out_dir, pfx);
    write_funcs_header(path, pfx, fl);

    snprintf(path,sizeof path,"%s/%s_full.c", out_dir, pfx);
    FILE *o=fopen(path,"w");
    if (!o){ fprintf(stderr,"[cg_emit] cannot write %s\n", path); exit(1); }
    fprintf(o,
        "/* %s_full.c - GENERATED by SmsRecomp. DO NOT EDIT (PRINCIPLES #19).\n"
        " * Recompiled Z80 function bodies. */\n"
        "#include \"%s_funcs.h\"\n\n", pfx, pfx);
    for (int h=0; h<cfg->ih_n; h++){        /* [insn_hooks]: per-game C functions */
        bool dup=false; for (int j=0;j<h;j++) if (!strcmp(cfg->ih_func[j], cfg->ih_func[h])) dup=true;
        if (!dup) fprintf(o,"int %s(void);   /* [insn_hooks] */\n", cfg->ih_func[h]);
    }
    if (cfg->ih_n) fprintf(o,"\n");
    G_CFG = cfg;
    int emitted=0;
    for (int i=0;i<n;i++){
        if (!fl->items[i].is_entry) continue;
        emit_function(o, rom, &fl->items[i], ents, n);
        emitted++;
    }
    fclose(o);
    /* a hook address that is no instruction start of any recompiled function (e.g. the middle of an
       instruction) would silently do nothing */
    for (int h=0; h<cfg->ih_n && h<GC_MAX_IH; h++)
        if (!G_IH_USED[h]) fprintf(stderr,"[cg_emit] ERROR: [insn_hooks] %s at 0x%04X is not an instruction of any recompiled function - hook NOT applied\n", cfg->ih_func[h], cfg->ih_addr[h]);

    snprintf(path,sizeof path,"%s/%s_dispatch.c", out_dir, pfx);
    write_dispatch(path, pfx, fl);

    snprintf(path,sizeof path,"%s/%s_layout.c", out_dir, pfx);
    write_layout(path, pfx, cfg, rom);

    free(ents);
    printf("[cg_emit] wrote %d functions to %s/%s_{full,dispatch,layout}.c (+%s_funcs.h)\n",
           emitted, out_dir, pfx, pfx);
    if (G_GAPS) printf("[cg_emit] %d fall-through gaps (overlapping or truncated decodes) jump explicitly to their successor (SMSREC_GAP_LOG=1 lists them)\n", G_GAPS);
}

/* ======================================================================== *
 *  Flat single-step AOT backend                                            *
 * ======================================================================== *
 *
 * Function-form recompilation is ideal when the Z80 owns the whole machine:
 * generated calls/gotos can run until sms_tick reaches a video event. A
 * coprocessor host instead needs instruction-boundary control to interleave
 * another CPU and shared devices. This emitter keeps the verified decoder,
 * timing table, and semantic helpers above, but makes PC and the guest stack
 * explicit and returns after exactly one instruction.
 *
 * Every byte in the flat image is a legal dispatch entry. That deliberately
 * trades generated-code size for correctness with computed jumps: no profile
 * manifest or guessed function boundary is needed, and runtime performs no
 * opcode fetch/decode. The host should validate the uploaded image CRC before
 * enabling this backend and retain an interpreter fallback for a different or
 * self-modified driver image. */

static bool flat_is_repeat_block(const Z80Insn *in)
{
    if (in->prefix != Z80_PFX_ED) return false;
    uint8_t op = in->opcode;
    return (op >= 0xB0 && op <= 0xB3) || (op >= 0xB8 && op <= 0xBB);
}

static void emit_flat_repeat(FILE *o, const Z80Insn *in, uint16_t addr,
                             uint16_t next)
{
    int grp = in->opcode & 3;
    const char *contc = (grp == 0) ? "z80_bc(s) != 0"
                      : (grp == 1) ? "z80_bc(s) != 0 && !(s->f & Z80_FLAG_Z)"
                                   : "s->b != 0";
    emit_block_body(o, in->opcode, "        ");
    fprintf(o, "        if (%s) { s->cyc += 21; s->pc = 0x%04X; }\n",
            contc, addr);
    fprintf(o, "        else { s->cyc += 16; s->pc = 0x%04X; }\n", next);
}

static void emit_flat_cf(FILE *o, const Z80Insn *in, uint16_t next)
{
    switch (in->cf) {
    case Z80_CF_RET:
        if (in->prefix == Z80_PFX_ED)
            fprintf(o, "        s->iff1 = s->iff2;\n");
        fprintf(o, "        s->pc = sms_read16(s->sp);\n");
        fprintf(o, "        s->sp = (uint16_t)(s->sp + 2);\n");
        break;

    case Z80_CF_RET_COND: {
        int cc = (in->opcode >> 3) & 7;
        fprintf(o, "        if (%s) { s->cyc += 6; s->pc = sms_read16(s->sp); s->sp = (uint16_t)(s->sp + 2); }\n",
                cond(cc));
        break;
    }

    case Z80_CF_JUMP:
        if (in->has_target) {
            fprintf(o, "        s->pc = 0x%04X;\n", in->target);
        } else {
            const char *idx = (in->prefix == Z80_PFX_DD) ? "s->ix"
                            : (in->prefix == Z80_PFX_FD) ? "s->iy"
                                                        : "z80_hl(s)";
            fprintf(o, "        s->pc = %s;\n", idx);
        }
        break;

    case Z80_CF_JUMP_COND:
        if (in->prefix == Z80_PFX_NONE && in->opcode == 0x10) {
            fprintf(o, "        s->b = (uint8_t)(s->b - 1);\n");
            fprintf(o, "        if (s->b != 0) { s->cyc += 5; s->pc = 0x%04X; }\n",
                    in->target);
        } else if (in->prefix == Z80_PFX_NONE && (in->opcode & 0xE7) == 0x20) {
            fprintf(o, "        if (%s) { s->cyc += 5; s->pc = 0x%04X; }\n",
                    cond((in->opcode >> 3) & 3), in->target);
        } else {
            fprintf(o, "        if (%s) s->pc = 0x%04X;\n",
                    cond((in->opcode >> 3) & 7), in->target);
        }
        break;

    case Z80_CF_CALL:
        fprintf(o, "        s->sp = (uint16_t)(s->sp - 2); sms_write16(s->sp, 0x%04X); s->pc = 0x%04X;\n",
                next, in->target);
        break;

    case Z80_CF_CALL_COND: {
        int cc = (in->opcode >> 3) & 7;
        fprintf(o, "        if (%s) { s->cyc += 7; s->sp = (uint16_t)(s->sp - 2); sms_write16(s->sp, 0x%04X); s->pc = 0x%04X; }\n",
                cond(cc), next, in->target);
        break;
    }

    default:
        break;
    }
}

static void emit_flat_body(FILE *o, const Z80Insn *in, uint16_t addr)
{
    uint16_t next = (uint16_t)(addr + in->length);
    fprintf(o, "        s->r = (uint8_t)((s->r & 0x80) | ((s->r + %d) & 0x7f));\n",
            in->prefix == Z80_PFX_NONE ? 1 : 2);
    fprintf(o, "        s->pc = 0x%04X;\n", next);

    if (flat_is_repeat_block(in)) {
        emit_flat_repeat(o, in, addr, next);
    } else {
        int base = cyc_base(in);
        if (base > 0) fprintf(o, "        s->cyc += %d;\n", base);
        if (in->is_halt) {
            fprintf(o, "        s->halted = true;\n");
        } else if (in->cf == Z80_CF_NONE) {
            emit_op(o, in);
        } else {
            emit_flat_cf(o, in, next);
        }
    }
}

static bool flat_same_bytes(const Z80Insn *a, const Z80Insn *b)
{
    return a->length == b->length && memcmp(a->raw, b->raw, a->length) == 0;
}

static void emit_flat_match(FILE *o, const Z80Insn *in, uint16_t addr)
{
    fprintf(o, "        if (");
    for (unsigned bi = 0; bi < in->length; ++bi) {
        if (bi) fprintf(o, " && ");
        fprintf(o, "sms_read8(0x%04X) == 0x%02X", (uint16_t)(addr + bi),
                in->raw[bi]);
    }
    fprintf(o, ") {\n");
    emit_flat_body(o, in, addr);
    fprintf(o, "            return;\n        }\n");
}

/* Some Genesis sound drivers self-modify operand bytes in otherwise-stable
 * instruction templates (notably loop counts and indexed sample-table
 * displacements). The opcode is still statically decoded; read only the
 * mutable operand at runtime so every new value does not become an interpreter
 * miss. Return true when a live-operand case was emitted. */
static bool emit_flat_live_operands(FILE *o, const Z80Insn *in, uint16_t addr)
{
    if (in->prefix == Z80_PFX_NONE && in->length == 3 &&
        (in->opcode == 0x22 || in->opcode == 0x2A ||
         in->opcode == 0x32 || in->opcode == 0x3A)) {
        fprintf(o, "        if (sms_read8(0x%04X) == 0x%02X) {\n", addr,
                in->opcode);
        fprintf(o, "        s->r = (uint8_t)((s->r & 0x80) | ((s->r + 1) & 0x7f));\n");
        fprintf(o, "        s->pc = 0x%04X;\n", (uint16_t)(addr + 3));
        fprintf(o, "        s->cyc += %d;\n", cyc_base(in));
        fprintf(o, "        uint16_t nn = sms_read16(0x%04X);\n",
                (uint16_t)(addr + 1));
        switch (in->opcode) {
        case 0x22: fprintf(o, "        sms_write16(nn, z80_hl(s));\n"); break;
        case 0x2A: fprintf(o, "        z80_set_hl(s, sms_read16(nn));\n"); break;
        case 0x32: fprintf(o, "        sms_write8(nn, s->a);\n"); break;
        case 0x3A: fprintf(o, "        s->a = sms_read8(nn);\n"); break;
        }
        if (in->opcode == 0x32)
            fprintf(o, "        s->wz = (uint16_t)((s->a << 8) | ((nn + 1) & 0xff));\n");
        else
            fprintf(o, "        s->wz = (uint16_t)(nn + 1);\n");
        fprintf(o, "            return;\n        }\n");
        return true;
    }

    if (in->prefix == Z80_PFX_NONE && (in->opcode & 0xC7) == 0x06 &&
        in->length == 2) {
        int y = (in->opcode >> 3) & 7;
        OpCtx c = {NULL, false, 0};
        char value[40];
        snprintf(value, sizeof value, "sms_read8(0x%04X)", (uint16_t)(addr + 1));
        fprintf(o, "        if (sms_read8(0x%04X) == 0x%02X) {\n", addr,
                in->opcode);
        fprintf(o, "        s->r = (uint8_t)((s->r & 0x80) | ((s->r + 1) & 0x7f));\n");
        fprintf(o, "        s->pc = 0x%04X;\n", (uint16_t)(addr + 2));
        fprintf(o, "        s->cyc += %d;\n", cyc_base(in));
        if (y == 6) fprintf(o, "        uint16_t ea = z80_hl(s);\n");
        fprintf(o, "        %s\n", r8w(&c, y, value));
        fprintf(o, "            return;\n        }\n");
        return true;
    }

    if ((in->prefix == Z80_PFX_DD || in->prefix == Z80_PFX_FD) &&
        in->uses_disp && in->length == 3 &&
        (in->opcode >> 6) == 2 && (in->opcode & 7) == 6) {
        const char *idx = in->prefix == Z80_PFX_DD ? "s->ix" : "s->iy";
        int alu = (in->opcode >> 3) & 7;
        fprintf(o, "        if (sms_read8(0x%04X) == 0x%02X && sms_read8(0x%04X) == 0x%02X) {\n",
                addr, in->raw[0], (uint16_t)(addr + 1), in->opcode);
        fprintf(o, "        s->r = (uint8_t)((s->r & 0x80) | ((s->r + 2) & 0x7f));\n");
        fprintf(o, "        s->pc = 0x%04X;\n", (uint16_t)(addr + 3));
        fprintf(o, "        s->cyc += %d;\n", cyc_base(in));
        fprintf(o, "        uint16_t ea = (uint16_t)(%s + (int8_t)sms_read8(0x%04X));\n",
                idx, (uint16_t)(addr + 2));
        fprintf(o, "        s->wz = ea;\n");
        emit_alu(o, alu, "sms_read8(ea)");
        fprintf(o, "            return;\n        }\n");
        return true;
    }
    return false;
}

void cg_emit_flat_step(const SmsRom *rom, const GameConfig *cfg,
                       const char *out_dir, const SmsRom *variants,
                       int variant_count)
{
    CG_MKDIR(out_dir);
    const char *pfx = cfg->output_prefix;
    size_t image_size = rom->size > 0x10000u ? 0x10000u : rom->size;
    for (int v = 0; v < variant_count; ++v) {
        size_t n = variants[v].size > 0x10000u ? 0x10000u : variants[v].size;
        if (n > image_size) image_size = n;
    }
    char path[600];

    snprintf(path, sizeof path, "%s/%s_step.h", out_dir, pfx);
    FILE *h = fopen(path, "w");
    if (!h) { fprintf(stderr, "[cg_flat] cannot write %s\n", path); exit(1); }
    fprintf(h,
        "/* %s_step.h - GENERATED by SmsRecomp --flat-step. DO NOT EDIT. */\n"
        "#pragma once\n"
        "#include <stdint.h>\n"
        "#include \"sms_runtime.h\"\n"
        "#include \"z80_ops.h\"\n\n"
        "extern const uint32_t %s_code_crc32;\n"
        "extern const uint32_t %s_code_size;\n"
        "void %s_step(void);\n",
        pfx, pfx, pfx, pfx);
    fclose(h);

    snprintf(path, sizeof path, "%s/%s_step.c", out_dir, pfx);
    FILE *o = fopen(path, "w");
    if (!o) { fprintf(stderr, "[cg_flat] cannot write %s\n", path); exit(1); }
    fprintf(o,
        "/* %s_step.c - GENERATED by SmsRecomp --flat-step. DO NOT EDIT.\n"
        " * Flat Z80 AOT dispatch: one decoded instruction per call. */\n"
        "#include \"%s_step.h\"\n\n"
        "const uint32_t %s_code_crc32 = 0x%08Xu;\n"
        "const uint32_t %s_code_size = 0x%X;\n\n"
        "void %s_step(void)\n"
        "{\n"
        "    Z80State *s = &g_z80;\n"
        "    switch (s->pc) {\n",
        pfx, pfx, pfx, rom->crc32, pfx, (unsigned)image_size, pfx);

    const SmsRom *images[9];
    images[0] = rom;
    for (int v = 0; v < variant_count; ++v) images[v + 1] = &variants[v];

    unsigned emitted = 0;
    unsigned alternatives = 0;
    for (size_t a = 0; a < image_size; ++a) {
        Z80Insn decoded[9];
        int unique_count = 0;
        for (int v = 0; v <= variant_count; ++v) {
            const SmsRom *img = images[v];
            size_t nbytes = img->size > 0x10000u ? 0x10000u : img->size;
            if (a >= nbytes) continue;
            Z80Insn in;
            int n = z80_decode(img->data + a, nbytes - a, (uint16_t)a, &in);
            if (n <= 0 || in.illegal) continue;
            bool duplicate = false;
            for (int u = 0; u < unique_count; ++u) {
                if (flat_same_bytes(&decoded[u], &in)) { duplicate = true; break; }
            }
            if (!duplicate) decoded[unique_count++] = in;
        }
        if (unique_count == 0) continue;
        uint16_t addr = (uint16_t)a;
        fprintf(o, "    case 0x%04X: { /* %s", addr, decoded[0].text);
        if (unique_count > 1) fprintf(o, " (+%d variant%s)", unique_count - 1,
                                      unique_count == 2 ? "" : "s");
        fprintf(o, " */\n");
        /* Genesis uploads its sound program into RAM while the Z80 is reset,
         * and some carts briefly run bootstrap/partial images before the final
         * driver is present. Guard every compiled alternative against the live
         * bytes. A different revision, incomplete upload, or uncaptured
         * self-modified instruction takes the host's explicit interpreter
         * fallback. Matching paths perform no runtime opcode decode. */
        bool same_shape = true;
        for (int u = 1; u < unique_count; ++u) {
            if (decoded[u].prefix != decoded[0].prefix ||
                decoded[u].opcode != decoded[0].opcode ||
                decoded[u].length != decoded[0].length) {
                same_shape = false;
                break;
            }
        }
        if (!(same_shape && emit_flat_live_operands(o, &decoded[0], addr))) {
            for (int u = 0; u < unique_count; ++u)
                emit_flat_match(o, &decoded[u], addr);
        }
        fprintf(o, "        sms_dispatch_miss(0x%04X);\n        return;\n    }\n", addr);
        emitted++;
        alternatives += (unsigned)(unique_count - 1);
    }

    fprintf(o,
        "    default:\n"
        "        sms_dispatch_miss(s->pc);\n"
        "        return;\n"
        "    }\n"
        "}\n");
    fclose(o);

    printf("[cg_flat] wrote %u instruction entries with %u byte-sequence variants (%zu-byte image) to %s/%s_step.{c,h}\n",
           emitted, alternatives, image_size, out_dir, pfx);
}
