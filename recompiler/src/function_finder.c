/*
 * function_finder.c — static reachability + per-function trace.
 * See function_finder.h and PRINCIPLES #16.
 */
#include "function_finder.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* ---- FuncList ---- */
void funclist_init(FuncList *fl){ fl->items=NULL; fl->count=0; fl->cap=0; }
void funclist_free(FuncList *fl){ free(fl->items); fl->items=NULL; fl->count=fl->cap=0; }

/* Any discovered entry at this address, regardless of bank (code-vs-data oracle
 * for dense jump-table bounding: a table cannot extend across known code). */
static bool funclist_has_code(const FuncList *fl, uint16_t addr,int bank){
    for (int i=0;i<fl->count;i++)
        if (fl->items[i].addr==addr && fl->items[i].is_entry &&
            (addr<0x400 || (fl->items[i].bank>=0?fl->items[i].bank:addr>>14)==bank)) return true;
    return false;
}
int funclist_find(const FuncList *fl, uint16_t addr, int bank){
    for (int i=0;i<fl->count;i++)
        if (fl->items[i].addr==addr && fl->items[i].bank==bank) return i;
    return -1;
}
int funclist_add(FuncList *fl, uint16_t addr, int bank, const char *name,
                 uint8_t source, bool is_entry){
    int idx = funclist_find(fl, addr, bank);
    if (idx >= 0){
        fl->items[idx].source |= source;
        if (is_entry) fl->items[idx].is_entry = true;
        if (name && name[0] && fl->items[idx].name[0]=='\0')
            snprintf(fl->items[idx].name,sizeof(fl->items[idx].name),"%s",name);
        return idx;
    }
    if (fl->count==fl->cap){ fl->cap = fl->cap? fl->cap*2:64;
        fl->items=(FuncEntry*)realloc(fl->items,(size_t)fl->cap*sizeof(FuncEntry)); }
    FuncEntry *e=&fl->items[fl->count];
    memset(e,0,sizeof(*e));
    e->addr=addr; e->bank=bank; e->source=source; e->is_entry=is_entry;
    if (name && name[0]) snprintf(e->name,sizeof(e->name),"%s",name);
    else if (bank >= 0)  snprintf(e->name,sizeof(e->name),"func_%04X_b%d",addr,bank);
    else                 snprintf(e->name,sizeof(e->name),"func_%04X",addr);
    return fl->count++;
}

void ff_seed_vectors(FuncList *fl){
    funclist_add(fl, Z80_RESET_VECTOR, -1, "vec_reset", FUNC_SRC_VECTOR, true);
    funclist_add(fl, Z80_IRQ_VECTOR,   -1, "vec_irq",   FUNC_SRC_VECTOR, true); /* 0x38 (== RST 38) */
    funclist_add(fl, Z80_NMI_VECTOR,   -1, "vec_nmi",   FUNC_SRC_VECTOR, true);
    for (int i=0;i<8;i++){
        char nm[16]; snprintf(nm,sizeof(nm),"rst_%02X",Z80_RST_VECTORS[i]);
        funclist_add(fl, Z80_RST_VECTORS[i], -1, nm, FUNC_SRC_VECTOR, true);
    }
}
int ff_visible_entries(const FuncList *fl,uint16_t start,int bank,uint16_t *out,int limit){
    int n=0;
    for(int i=0;i<limit && i<fl->count;i++){
        const FuncEntry *f=&fl->items[i];if(!f->is_entry)continue;
        int slot=f->addr>>14;
        int expected=f->addr<0x400?0:((slot==(start>>14)&&bank>=0)?bank:slot);
        int actual=f->addr<0x400?0:(f->bank>=0?f->bank:slot);
        if(expected==actual)out[n++]=f->addr;
    }
    return n;
}

/* ---- tracer ---- */
static void labels_add(TraceResult *t, uint16_t a){
    for (int i=0;i<t->label_count;i++) if (t->labels[i]==a) return;
    if (t->label_count==t->label_cap){ t->label_cap=t->label_cap?t->label_cap*2:16;
        t->labels=(uint16_t*)realloc(t->labels,(size_t)t->label_cap*sizeof(uint16_t)); }
    t->labels[t->label_count++]=a;
}
static bool insns_have(TraceResult *t, uint16_t a){
    for (int i=0;i<t->insn_count;i++) if (t->insns[i].addr==a) return true;
    return false;
}
static void insns_add(TraceResult *t, uint16_t a, const Z80Insn *in){
    if (t->insn_count==t->insn_cap){ t->insn_cap=t->insn_cap?t->insn_cap*2:64;
        t->insns=(TracedInsn*)realloc(t->insns,(size_t)t->insn_cap*sizeof(TracedInsn)); }
    t->insns[t->insn_count].addr=a; t->insns[t->insn_count].insn=*in; t->insn_count++;
}
static bool is_entry_addr(const uint16_t *entries,int n,uint16_t a){
    for (int i=0;i<n;i++) if (entries[i]==a) return true;
    return false;
}

/* ---- per-slot bank tracking ---- *
 * The mapper idiom is `ld a,#n ; <stores that preserve A> ; ld ($FFFx),a`. A
 * naive "previous insn must be ld a,#n" match misses the very common case where
 * the loaded bank number is first stashed to a RAM mirror, e.g.
 *   ld a,$02 ; ld ($D118),a ; ld ($FFFE),a   (Sonic Blast GG reset)
 * so we instead carry the statically-known value of A across instructions and
 * apply it whenever a frame register is written. When A's value is not
 * statically determinable at a frame-register write, the slot bank becomes
 * runtime-determined and its targets are deferred to call_by_address. */
void bankstate_init(BankState *bs, uint16_t entry, int entry_bank){
    bs->slot[0]=0;     bs->slot[1]=1;     bs->slot[2]=2;
    bs->known[0]=true; bs->known[1]=true; bs->known[2]=false;
    bs->a_known = -1;
    bs->hl_known = -1;
    int es = entry >> 14;            /* entry's slot (0/1/2) */
    if (entry_bank >= 0 && es < 3){
        bs->slot[es]  = entry_bank;
        bs->known[es] = true;
    }
}
/* True if `in` overwrites A with a value we don't model below (so A's tracked
 * value must drop to unknown). ld a,#n / inc a / dec a / xor a / sub a / and a /
 * or a are handled explicitly in bankstate_step; everything here is the rest of
 * the A-clobbering set. CP (no A write) and stores/ld r,a (A preserved) are not. */
static bool insn_clobbers_a(const Z80Insn *in){
    switch (in->prefix){
    case Z80_PFX_NONE: {
        uint8_t op = in->opcode;
        if (op >= 0x78 && op <= 0x7F) return true;       /* ld a,r / ld a,(hl)        */
        if (op >= 0x80 && op <= 0xB7) return true;        /* add..or a,r (cp 0xB8-BF: no) */
        switch (op){
            case 0x0A: case 0x1A: case 0x3A:              /* ld a,(bc)/(de)/(nn)       */
            case 0x07: case 0x0F: case 0x17: case 0x1F:   /* rlca rrca rla rra         */
            case 0x27: case 0x2F:                          /* daa cpl                   */
            case 0x08: case 0xF1:                          /* ex af,af' ; pop af        */
            case 0xC6: case 0xCE: case 0xD6: case 0xDE:   /* add/adc/sub/sbc a,n       */
            case 0xE6: case 0xEE: case 0xF6:              /* and/xor/or n (cp n 0xFE:no)*/
                return true;
        }
        return false;
    }
    case Z80_PFX_ED: {
        switch (in->opcode){
            case 0x44: case 0x4C: case 0x54: case 0x5C:   /* neg (and mirrors)         */
            case 0x64: case 0x6C: case 0x74: case 0x7C:
            case 0x57: case 0x5F:                          /* ld a,i ; ld a,r           */
            case 0x67: case 0x6F:                          /* rrd ; rld                 */
                return true;
        }
        return false;
    }
    case Z80_PFX_DD: case Z80_PFX_FD: {
        uint8_t op = in->opcode;
        if (op == 0x3E || op == 0x3C || op == 0x3D) return true;  /* ld/inc/dec a (rare) */
        if (op >= 0x78 && op <= 0x7F) return true;        /* ld a,(ix+d)/ixh/ixl       */
        if (op >= 0x80 && op <= 0xB7) return true;        /* alu a,(ix+d)/ixh/ixl      */
        return false;
    }
    case Z80_PFX_CB: {                                     /* rot/shift & res/set on A  */
        uint8_t op = in->opcode;
        if ((op & 0x07) == 0x07 && (op < 0x40 || op >= 0x80)) return true;
        return false;
    }
    default:                                               /* DDCB/FDCB act on (IX/IY+d)*/
        return false;
    }
}
/* Mapper write of a known value `v` to frame register `reg` ($FFFD/E/F). */
static void bank_write_reg(BankState *bs, uint16_t reg, int v){
    int slot = reg==0xFFFD?0 : reg==0xFFFE?1 : reg==0xFFFF?2 : -1;
    if (slot < 0) return;
    if (v >= 0){ bs->slot[slot] = v & 0xFF; bs->known[slot] = true; }
    else         bs->known[slot] = false;                /* runtime-determined: defer */
}
static void bank_set(BankState *bs, int slot){
    if (bs->a_known >= 0){ bs->slot[slot] = bs->a_known; bs->known[slot] = true; }
    else                   bs->known[slot] = false;       /* runtime-determined: defer */
}
/* Pager registry: functions whose straight-line effect (entered with A=bank) is
 * one or more Sega mapper writes `ld ($FFFD/E/F),a`, mapping a value into a slot.
 * The bank-multiplexed dispatch idiom `ld a,bank ; call pager ; call $8xxx` sets
 * the slot bank inside the helper, so bank state must follow the call to resolve
 * which (addr,bank) variant the subsequent slot call reaches.
 *
 * The written value is modeled exactly as a function of the incoming A: either a
 * CONSTANT (A was reloaded, e.g. rst $08 does slot0<-0) or AFFINE A+delta (e.g.
 * rst $10 does slot1<-A+1, slot2<-A+2; $2078 does slot2<-A). A pager can write
 * multiple slots. Mis-modeling this (assuming slot<-A verbatim) seeds wrong-bank
 * variants -> miscompiles, so the transform is tracked precisely. */
typedef enum { PG_CONST, PG_AFFINE } PagerMode;
static struct {
    uint16_t addr; int n;
    struct { int slot; PagerMode mode; int val; } eff[3];   /* val = const, or affine delta */
} g_pager[64];
static int g_pager_n;
static int pager_index(uint16_t addr){
    for (int i=0;i<g_pager_n;i++) if (g_pager[i].addr==addr) return i;
    return -1;
}
void bankstate_step(BankState *bs, const TracedInsn *cur, const TracedInsn *prev){
    (void)prev;
    const Z80Insn *in = &cur->insn;
    /* HL-addressed mapper writes: `ld hl,$FFFx ; ld (hl),n` (or `ld (hl),a`), as in
     * Phantasy Star's CallSndUpdate (`ld hl,$FFFF ; ld (hl),:Bank12 ; jp $8043`).
     * HL is only trusted for the single next instruction (conservative). */
    {
        int hl_prev = bs->hl_known;
        bs->hl_known = -1;
        if (in->prefix == Z80_PFX_NONE){
            if (in->opcode == 0x21) bs->hl_known = in->imm;                               /* ld hl,nn */
            else if (hl_prev >= 0xFFFC && hl_prev <= 0xFFFF){
                if (in->opcode == 0x36) bank_write_reg(bs, (uint16_t)hl_prev, in->imm & 0xFF); /* ld (hl),n */
                else if (in->opcode == 0x77) bank_write_reg(bs, (uint16_t)hl_prev, bs->a_known); /* ld (hl),a */
            }
        }
    }
    if (in->prefix == Z80_PFX_NONE){
        switch (in->opcode){
        case 0x3E: bs->a_known = (uint8_t)in->imm; break;                         /* ld a,n */
        case 0x3C: if (bs->a_known>=0) bs->a_known=(bs->a_known+1)&0xFF; break;    /* inc a  */
        case 0x3D: if (bs->a_known>=0) bs->a_known=(bs->a_known-1)&0xFF; break;    /* dec a  */
        case 0xAF: bs->a_known = 0; break;                                        /* xor a  */
        case 0x97: bs->a_known = 0; break;                                        /* sub a  */
        case 0xA7: case 0xB7: break;                          /* and a / or a: A unchanged  */
        case 0x32:                                            /* ld (nn),a: A preserved     */
            switch (in->imm){
                case 0xFFFD: bank_set(bs,0); break;
                case 0xFFFE: bank_set(bs,1); break;
                case 0xFFFF: bank_set(bs,2); break;
            }
            break;
        default:
            if (insn_clobbers_a(in)) bs->a_known = -1;
            break;
        }
    } else if (insn_clobbers_a(in)){
        bs->a_known = -1;
    }
    /* `call pager` applies the pager's mapper writes (idiom: `ld a,bank ; call
     * pager ; call $8xxx`). Only an UNCONDITIONAL call is certain to run them; a
     * conditional call may be skipped, leaving the banks unchanged. A CONST write
     * applies regardless of A; an AFFINE write needs A statically known. */
    if (in->cf==Z80_CF_CALL && in->has_target){
        int pi = pager_index(in->target);
        if (pi >= 0){
            for (int e=0;e<g_pager[pi].n;e++){
                int sl=g_pager[pi].eff[e].slot;
                if (g_pager[pi].eff[e].mode==PG_CONST){
                    bs->slot[sl]=g_pager[pi].eff[e].val & 0xFF; bs->known[sl]=true;
                } else if (bs->a_known>=0){
                    bs->slot[sl]=(bs->a_known + g_pager[pi].eff[e].val) & 0xFF; bs->known[sl]=true;
                } else {
                    bs->known[sl]=false;     /* affine but A unknown: defer */
                }
            }
        }
    }
}
bool bankstate_target(const BankState *bs, uint16_t T, int *out_bank){
    if (T >= 0xC000) return false;           /* RAM, not code */
    int slot = T >> 14;
    if (!bs->known[slot]) return false;       /* bank runtime-determined: defer */
    int b = bs->slot[slot];
    if (T < 0x0400) b = 0;                    /* fixed first 1 KB */
    *out_bank = (b == slot) ? -1 : b;         /* default mapping -> fixed (-1) */
    return true;
}

static const Z80Insn *tr_insn_at(const TraceResult *t, uint16_t a){
    for (int i=0;i<t->insn_count;i++) if (t->insns[i].addr==a) return &t->insns[i].insn;
    return NULL;
}

/* Classify `start` as a pager by symbolically executing its straight-line entry
 * path, tracking A as either CONST c or AFFINE (incoming + delta), and recording
 * every `ld ($FFFD/E/F),a` as a slot write of the current A expression. Mapper:
 * FFFD->slot0, FFFE->slot1, FFFF->slot2; $FFFC (RAM control) is ignored. Walks
 * fall-through only and stops the moment A becomes unmodelable (an unmodeled
 * A-clobber) or control flow leaves — so every recorded effect is exact. */
static void detect_pager(const TraceResult *tr, uint16_t start){
    uint16_t a = start;
    bool is_const=false; int cval=0, delta=0;        /* A = is_const? cval : (incoming+delta) */
    struct { int slot; PagerMode mode; int val; } eff[3]; int neff=0;
    bool reached_ret = false;     /* a pager's writes are only its effect if it then simply returns */
    bool unknown = false;         /* A was overwritten by something unmodelled (until a constant load) */
    for (int guard=0; guard<32; guard++){
        const Z80Insn *in = tr_insn_at(tr, a);
        if (!in || in->prefix!=Z80_PFX_NONE) break;
        uint8_t op=in->opcode;
        if (in->cf == Z80_CF_RET){ reached_ret = true; break; }
        if (op==0x32){                                       /* ld (nn),a (A preserved) */
            int slot = in->imm==0xFFFD?0 : in->imm==0xFFFE?1 : in->imm==0xFFFF?2 : -1;
            if (slot>=0 && unknown) { neff = 0; break; }     /* a mapper write of an unknown value: no pager */
            if (slot>=0 && neff<3){
                eff[neff].slot=slot;
                eff[neff].mode=is_const?PG_CONST:PG_AFFINE;
                eff[neff].val =is_const?(cval&0xFF):(delta&0xFF);
                neff++;
            }
        }
        else if (op==0x3E){ is_const=true; cval=(uint8_t)in->imm; unknown=false; }   /* ld a,n   */
        else if (op==0x3C){ if(is_const)cval++; else delta++; }       /* inc a    */
        else if (op==0x3D){ if(is_const)cval--; else delta--; }       /* dec a    */
        else if (op==0xAF||op==0x97){ is_const=true; cval=0; unknown=false; }        /* xor a / sub a */
        else if (op==0xA7||op==0xB7){ /* and a / or a: A value unchanged */ }
        else {
            if (in->cf != Z80_CF_NONE) break;                /* left the fall-through path */
            /* A overwritten by something not modelled (ld a,(nn) / ld a,r / pop af ...): unknown until a
               constant load. Golvellius Plus `Enter16: ld a,($FFFF) ; ld (SavedBank),a ; ld a,16 ;
               ld ($FFFF),a ; ret` saves the bank, then maps a constant one: a pager for bank 16. */
            if (insn_clobbers_a(in)) { unknown = true; is_const = false; delta = 0; }
        }
        a = (uint16_t)(a + in->length);
    }
    /* Phantasy Star Retranslation: `$0486 ld a,29 ; ld ($FFFE),a ; push ix ; call ... ; ld a,1 ; ld ($FFFE),a ; ret`
     * pages a bank in and RESTORES it. Walking only the first instructions (stopped by the DD-prefixed push)
     * made that look like a permanent slot-1 switch and the tracer then decoded bank 29 as code. */
    if (neff>0 && reached_ret && pager_index(start)<0 && g_pager_n < (int)(sizeof g_pager/sizeof g_pager[0])){
        g_pager[g_pager_n].addr=start; g_pager[g_pager_n].n=neff;
        for (int e=0;e<neff;e++){
            g_pager[g_pager_n].eff[e].slot=eff[e].slot;
            g_pager[g_pager_n].eff[e].mode=eff[e].mode;
            g_pager[g_pager_n].eff[e].val =eff[e].val;
        }
        g_pager_n++;
    }
}

/* Does `in` modify any part of register pair `preg` (0=BC 1=DE 2=HL 3=AF 4=IX
 * 5=IY)?  Used to trace a pushed register back to its defining `ld rr,nn` across
 * intervening instructions: the trace stops the moment the pair is redefined by
 * anything other than that immediate load. Errs toward TRUE (stop) on ambiguous
 * forms so a stale immediate is never mistaken for a live continuation. */
static bool insn_writes_rp(const Z80Insn *in, int preg){
    uint8_t op = in->opcode;
    /* A CALL / RST may return anything in any register: a pushed value is never resolved through
     * one. Golvellius $212B `ld hl,$2149 ; push hl ; ld a,$73 ; call $0E0B ; push hl ; ...` (the
     * asset loader returns the routine's address in HL): the second push was resolved to $2149, so
     * `$213D jr $2141` was compiled as a call with continuation $2149 and the jump to the routine
     * (GAME OVER + password) was dropped. */
    if (in->cf==Z80_CF_CALL || in->cf==Z80_CF_CALL_COND) return true;
    switch (in->prefix){
    case Z80_PFX_NONE:
        if (op==0xEB) return (preg==1 || preg==2);            /* ex de,hl   */
        if (op==0xE3) return (preg==2);                        /* ex (sp),hl */
        switch (preg){
        case 0: /* BC */ if (op==0x01||op==0x03||op==0x0B||op==0x06||op==0x0E||op==0xC1) return true;
                         return (op>=0x40 && op<=0x4F);        /* ld b,r / ld c,r */
        case 1: /* DE */ if (op==0x11||op==0x13||op==0x1B||op==0x16||op==0x1E||op==0xD1) return true;
                         return (op>=0x50 && op<=0x5F);        /* ld d,r / ld e,r */
        case 2: /* HL */ if (op==0x21||op==0x23||op==0x2B||op==0x26||op==0x2E||op==0x2A||op==0xE1) return true;
                         if (op==0x09||op==0x19||op==0x29||op==0x39) return true; /* add hl,rr */
                         return (op>=0x60 && op<=0x6F);        /* ld h,r / ld l,r */
        case 3: /* AF */ if (op==0xF1||op==0x08) return true; return insn_clobbers_a(in);
        default: return false;                                 /* unprefixed leaves IX/IY untouched */
        }
    case Z80_PFX_DD: case Z80_PFX_FD: {
        int self = (in->prefix==Z80_PFX_DD)?4:5;
        if (preg==self){
            if (op==0x21||op==0x23||op==0x2B||op==0x2A||op==0xE1) return true;
            if (op==0x09||op==0x19||op==0x29||op==0x39) return true;
            return (op==0x26||op==0x2E||(op>=0x60 && op<=0x6F));
        }
        if (preg==4||preg==5) return false;                    /* the other index reg is untouched */
        return true;                                           /* DD/FD ld/alu may hit B/C/D/E/A: conservative */
    }
    case Z80_PFX_ED:
        if (preg==0 && op==0x4B) return true;                  /* ld bc,(nn) */
        if (preg==1 && op==0x5B) return true;                  /* ld de,(nn) */
        if (preg==2 && (op==0x42||op==0x52||op==0x62||op==0x72||
                        op==0x4A||op==0x5A||op==0x6A||op==0x7A||op==0x6B||op==0x7B)) return true;
        if (op==0xA0||op==0xA1||op==0xA8||op==0xA9||
            op==0xB0||op==0xB1||op==0xB8||op==0xB9) return true; /* block ops touch BC/DE/HL */
        if (preg==3) return insn_clobbers_a(in);
        return false;
    case Z80_PFX_CB:
        if (op>=0x40 && op<=0x7F) return false;                /* BIT: no write */
        switch (op&7){ case 0: case 1: return preg==0; case 2: case 3: return preg==1;
                       case 4: case 5: return preg==2; case 7: return preg==3; default: return false; }
    default: return true;                                      /* DDCB/FDCB etc.: conservative */
    }
}
static bool push_feeds_call(const TraceResult *t, int i);
bool trace_computed_call(const TraceResult *t, uint16_t jp_addr, uint16_t *cont_addr){
    uint16_t pa; return trace_computed_call_push(t, jp_addr, cont_addr, &pa);
}
bool trace_computed_call_push(const TraceResult *t, uint16_t jp_addr, uint16_t *cont_addr, uint16_t *push_addr){
    /* The Z80 synthesises `call (hl)` as `ld rr,ret ; push rr ; ... ; jp (hl)`.
     * The push is often immediately before the jp, but it can be SEPARATED from
     * it by the address computation that reloads the jump register — notably a
     * jump-table fetch: `ld hl,ret ; push hl ; ld hl,base ; add hl,bc ; ld c,(hl)
     * ; inc hl ; ld h,(hl) ; ld l,c ; jp (hl)`. So recover the continuation as
     * the 16-bit immediate that fed whatever value is still on TOP of the stack
     * at the jp (balancing push/pop over the contiguous block). */
    int ji=-1; for (int i=0;i<t->insn_count;i++) if (t->insns[i].addr==jp_addr){ ji=i; break; }
    if (ji<0) return false;
    int pend=0;                                 /* pops seen going backward, awaiting a push */
    int incsp=0;                                /* `inc sp` seen (two = one pop) */
    for (int i=ji-1; i>=0; i--){
        const TracedInsn *cur=&t->insns[i], *nxt=&t->insns[i+1];
        if ((uint16_t)(cur->addr + cur->insn.length) != nxt->addr) break;  /* left the block */
        const Z80Insn *in=&cur->insn;
        if (in->cf==Z80_CF_RET || in->cf==Z80_CF_JUMP) break;  /* a prior block's terminator (incl. unconditional jp/jr/jp (hl)) */
        int preg=-1, ispop=0;
        if (in->prefix==Z80_PFX_NONE){
            switch (in->opcode){
                case 0xC5: preg=0; break; case 0xD5: preg=1; break;
                case 0xE5: preg=2; break; case 0xF5: preg=3; break;
                case 0xC1: case 0xD1: case 0xE1: case 0xF1: ispop=1; break;
                /* `inc sp ; inc sp` drops a pushed word = a pop (Miracle Warriors' divide $249F:
                 * `push hl ; sbc hl,de ; ... ex (sp),hl ; inc sp ; inc sp`); any other SP change
                 * leaves the stack shape unknown. */
                case 0x33: if (++incsp == 2){ incsp=0; ispop=1; } break;
                case 0x3B: case 0xF9: case 0x31: return false;
                case 0xE3: return false;      /* ex (sp),hl: the top word is no longer the pushed one */
            }
        } else if (in->prefix==Z80_PFX_DD || in->prefix==Z80_PFX_FD){
            if      (in->opcode==0xE5) preg=(in->prefix==Z80_PFX_DD)?4:5;
            else if (in->opcode==0xE1) ispop=1;
            else if (in->opcode==0xF9) return false;     /* ld sp,ix/iy */
            else if (in->opcode==0xE3) return false;     /* ex (sp),ix/iy */
        } else if (in->prefix==Z80_PFX_ED && in->opcode==0x7B){
            return false;                               /* ld sp,(nn) */
        }
        if (ispop){ pend++; continue; }
        if (preg>=0){
            if (pend>0){ pend--; continue; }    /* this push is popped before the jp */
            if (push_feeds_call(t, i)) continue;    /* consumed by a `push cont ; call F` */
            /* Top-of-stack push of `preg`: trace it back to the `ld preg,nn16`
             * that produced the value, skipping instructions that don't write
             * preg (e.g. the `jp` between `ld hl,ret` and `push hl` in a
             * table-dispatch trampoline). Stop if preg is otherwise redefined. */
            for (int j=i-1; j>=0; j--){
                const Z80Insn *ld=&t->insns[j].insn;
                int lr = (ld->prefix==Z80_PFX_NONE)
                       ? (ld->opcode==0x01?0:ld->opcode==0x11?1:ld->opcode==0x21?2:-1)
                       : (((ld->prefix==Z80_PFX_DD||ld->prefix==Z80_PFX_FD)&&ld->opcode==0x21)
                           ?(ld->prefix==Z80_PFX_DD?4:5):-1);
                if (lr==preg && ld->imm_bits==16){ *cont_addr=ld->imm; *push_addr=cur->addr; return true; }
                if (insn_writes_rp(ld, preg)) break;  /* redefined by a non-immediate */
            }
            return false;                       /* couldn't resolve to an immediate */
        }
    }
    return false;
}
/* push register index of a `push rr` (0=bc 1=de 2=hl 3=af 4=ix 5=iy), or -1 */
static int push_reg(const Z80Insn *in){
    if (in->prefix==Z80_PFX_NONE){
        switch (in->opcode){ case 0xC5: return 0; case 0xD5: return 1; case 0xE5: return 2; case 0xF5: return 3; }
    } else if ((in->prefix==Z80_PFX_DD || in->prefix==Z80_PFX_FD) && in->opcode==0xE5)
        return (in->prefix==Z80_PFX_DD)?4:5;
    return -1;
}
/* `ld rr,cont ; push rr ; call F` where F discards its own return address (`pop hl ; ret`,
 * Phantasy Star LABEL_787B) so its RET resumes at `cont`. Returns true and sets *cont_addr
 * when the instruction right before the call is a push of an immediately-loaded register. */
bool trace_push_call(const TraceResult *t, uint16_t call_addr, uint16_t *cont_addr){
    int ci=-1; for (int i=0;i<t->insn_count;i++) if (t->insns[i].addr==call_addr){ ci=i; break; }
    if (ci<1) return false;
    const Z80Insn *c=&t->insns[ci].insn;
    if (!((c->cf==Z80_CF_CALL || c->cf==Z80_CF_CALL_COND) && c->has_target)) return false;
    const TracedInsn *p=&t->insns[ci-1];
    if ((uint16_t)(p->addr + p->insn.length) != call_addr) return false;
    int preg=push_reg(&p->insn);
    if (preg<0 || preg==3) return false;
    for (int j=ci-2; j>=0; j--){
        const TracedInsn *cur=&t->insns[j], *nxt=&t->insns[j+1];
        if ((uint16_t)(cur->addr + cur->insn.length) != nxt->addr) return false;
        const Z80Insn *ld=&cur->insn;
        if (ld->cf!=Z80_CF_NONE) return false;
        int lr = (ld->prefix==Z80_PFX_NONE)
               ? (ld->opcode==0x01?0:ld->opcode==0x11?1:ld->opcode==0x21?2:-1)
               : (((ld->prefix==Z80_PFX_DD||ld->prefix==Z80_PFX_FD)&&ld->opcode==0x21)
                   ?(ld->prefix==Z80_PFX_DD?4:5):-1);
        if (lr==preg && ld->imm_bits==16){ *cont_addr=ld->imm; return true; }
        if (insn_writes_rp(ld, preg)) return false;
    }
    return false;
}
/* A `push rr` immediately followed by a CALL whose callee consumes it (trace_push_call) is
 * not an unmatched push for the computed-jump scans below. */
static bool push_feeds_call(const TraceResult *t, int i){
    if (i+1 >= t->insn_count) return false;
    const TracedInsn *nx=&t->insns[i+1];
    if (nx->addr != (uint16_t)(t->insns[i].addr + t->insns[i].insn.length)) return false;
    uint16_t c; return trace_push_call(t, nx->addr, &c);
}
/* `push rr ; ... ; ret` = computed jump to the pushed address (Golvellius: `push hl ; ld l,a ; ... ; ret`).
 * An unconditional RET whose straight-line block ends with an UNMATCHED push is not a return.
 * A second unmatched push below it, fed by `ld rr,nn16`, is the continuation the target's own
 * `ret` resumes at (same contract as a computed call). */
static bool ret_jump_scan(const TraceResult *t, uint16_t ret_addr, uint16_t *cont_addr, bool *has_cont,
                          uint16_t *tgt_addr, bool *has_tgt);
static bool ret_dataflow(const TraceResult *t, int ri, int *site0, int *site1, bool *hyp);
static bool g_df_cc;           /* the last ret_dataflow claim came through a `push cont ; jp cc,T` edge */
static bool g_rj_cc;           /* ... and the last ret_jump_scan used such a claim */
bool trace_ret_jump(const TraceResult *t, uint16_t ret_addr, uint16_t *cont_addr, bool *has_cont){
    uint16_t tg; bool ht; return ret_jump_scan(t, ret_addr, cont_addr, has_cont, &tg, &ht);
}
/* The pushed jump TARGET of a `push target ; ... ; ret [cc]` computed jump, when it is a constant
 * (`ld rr,nn16 ; push rr`, e.g. Golvellius $1B3D `ld hl,$1B74 ; push hl ; ... ; ret c`): the
 * finder registers it as a function entry, else the RET dispatches to an unknown address. */
static uint16_t g_rj_push;     /* address of the target push found by the last ret_jump_scan */
bool trace_ret_jump_push(const TraceResult *t, uint16_t ret_addr, uint16_t *push_addr){
    uint16_t c, tg; bool hc, ht;
    if (!ret_jump_scan(t, ret_addr, &c, &hc, &tg, &ht)) return false;
    *push_addr = g_rj_push; return true;
}
bool trace_ret_jump_target(const TraceResult *t, uint16_t ret_addr, uint16_t *tgt_addr){
    uint16_t c; bool hc, ht=false;
    return ret_jump_scan(t, ret_addr, &c, &hc, tgt_addr, &ht) && ht;
}
/* for discovery: a target to register as a function entry. Not one that is inside this trace when
 * the claim came through a `push cont ; jp cc,T` edge (see ret_dataflow): there the codegen jumps
 * to the label, and the edge may become a call later */
bool trace_ret_jump_target_reg(const TraceResult *t, uint16_t ret_addr, uint16_t *tgt_addr){
    if (!trace_ret_jump_target(t, ret_addr, tgt_addr)) return false;
    return !(g_rj_cc && insns_have((TraceResult*)t, *tgt_addr));
}
static bool ret_jump_scan(const TraceResult *t, uint16_t ret_addr, uint16_t *cont_addr, bool *has_cont,
                          uint16_t *tgt_addr, bool *has_tgt){
    *has_tgt=false;
    int ri=-1; for (int i=0;i<t->insn_count;i++) if (t->insns[i].addr==ret_addr){ ri=i; break; }
    if (ri<0) return false;
    const Z80Insn *r=&t->insns[ri].insn;
    if (r->prefix!=Z80_PFX_NONE) return false;
    if (!((r->cf==Z80_CF_RET && r->opcode==0xC9) || (r->cf==Z80_CF_RET_COND && (r->opcode&0xC7)==0xC0))) return false;
    *has_cont=false;
    int pend=0, found=0, fidx[2]={-1,-1}, fpreg[2]={-1,-1};
    int incsp=0;
    for (int i=ri-1; i>=0 && found<2; i--){
        const TracedInsn *cur=&t->insns[i], *nxt=&t->insns[i+1];
        if ((uint16_t)(cur->addr + cur->insn.length) != nxt->addr) break;
        const Z80Insn *in=&cur->insn;
        if (in->cf==Z80_CF_RET || in->cf==Z80_CF_JUMP) break;
        int preg=-1, ispop=0;
        if (in->prefix==Z80_PFX_NONE){
            switch (in->opcode){
                case 0xC5: preg=0; break; case 0xD5: preg=1; break;
                case 0xE5: preg=2; break; case 0xF5: preg=3; break;
                case 0xC1: case 0xD1: case 0xE1: case 0xF1: ispop=1; break;
                /* `inc sp ; inc sp` drops a pushed word = a pop (Miracle Warriors' divide $249F:
                 * `push hl ; sbc hl,de ; ... ex (sp),hl ; inc sp ; inc sp`); any other SP change
                 * leaves the stack shape unknown. */
                case 0x33: if (++incsp == 2){ incsp=0; ispop=1; } break;
                case 0x3B: case 0xF9: case 0x31: return false;
                case 0xE3: return false;      /* ex (sp),hl: the top word is no longer the pushed one */
            }
        } else if (in->prefix==Z80_PFX_DD || in->prefix==Z80_PFX_FD){
            if      (in->opcode==0xE5) preg=(in->prefix==Z80_PFX_DD)?4:5;
            else if (in->opcode==0xE1) ispop=1;
            else if (in->opcode==0xF9) return false;     /* ld sp,ix/iy */
            else if (in->opcode==0xE3) return false;     /* ex (sp),ix/iy */
        } else if (in->prefix==Z80_PFX_ED && in->opcode==0x7B){
            return false;                               /* ld sp,(nn) */
        }
        if (ispop){ pend++; continue; }
        if (preg>=0){
            if (pend>0){ pend--; continue; }
            if (push_feeds_call(t, i)) continue;    /* consumed by a `push cont ; call F` */
            fidx[found]=i; fpreg[found]=preg; found++;
        }
    }
    bool via_df=false, df_hyp=false;
    g_rj_cc=false;
    if (found==0){                                    /* not in this block: cross-block dataflow */
        int s0, s1;
        if (!ret_dataflow(t, ri, &s0, &s1, &df_hyp)) return false;
        g_rj_cc=g_df_cc;
        fidx[0]=s0; fpreg[0]=push_reg(&t->insns[s0].insn); found=1;
        if (s1>=0){ fidx[1]=s1; fpreg[1]=push_reg(&t->insns[s1].insn); found=2; }
        via_df=true;
    }
    g_rj_push = t->insns[fidx[0]].addr;
    for (int j=fidx[0]-1; j>=0; j--){                 /* resolve the target push to a constant */
        const Z80Insn *ld=&t->insns[j].insn;
        int lr = (ld->prefix==Z80_PFX_NONE)
               ? (ld->opcode==0x01?0:ld->opcode==0x11?1:ld->opcode==0x21?2:-1)
               : (((ld->prefix==Z80_PFX_DD||ld->prefix==Z80_PFX_FD)&&ld->opcode==0x21)
                   ?(ld->prefix==Z80_PFX_DD?4:5):-1);
        if (lr==fpreg[0] && ld->imm_bits==16){ *tgt_addr=ld->imm; *has_tgt=true; break; }
        if (insn_writes_rp(ld, fpreg[0])) break;
        if ((uint16_t)(t->insns[j].addr + ld->length) != t->insns[j+1].addr) break;   /* stay in the block */
    }
    /* A non-constant target is fine too (the codegen pops the word and dispatches by address): the
     * dataflow only claims a RET that every path reaches with this function's own words still on
     * the stack, which can never be a real return. Golvellius $212B: `ld hl,$2149 ; push hl ;
     * ld a,$73 ; call $0E0B ; push hl ; ... jr ... ; call $1F33 ; ... ; ret` = jump to the asset
     * loader's result (bank 7 $82FA, GAME OVER + password), whose RET resumes at $2149; the jr
     * stops the block-local scan, and before this the RET was a plain return (the Game Over
     * screen never appeared, `[stack] call at 0x0469`). Not on a path that exists only if a
     * `push cont ; call F` callee dropped its own return (df_hyp): Golvellius $0FFC `push af ;
     * push bc ; push de ; call $0F1B` with DE = $0DC0 (a VRAM address, not a continuation) would
     * make the pad routine's RET at $0DC9 a "jump". */
    if (via_df && !*has_tgt && df_hyp) return false;
    /* ... and only when the pushed register gets its value in this function, in the push's own
     * block (a call, a load, ...). A register the CALLER set is the trampoline contract instead:
     * Miracle Warriors `ld hl,$8DEF ; jp $9053` with $9053 = `push hl ; ...` is compiled as a call
     * with continuation $8DEF, so the RET at $90E2 must stay a plain return to it. */
    if (via_df && !*has_tgt){
        bool defined=false;
        for (int j=fidx[0]-1; j>=0; j--){
            if ((uint16_t)(t->insns[j].addr + t->insns[j].insn.length) != t->insns[j+1].addr) break;
            if (insn_writes_rp(&t->insns[j].insn, fpreg[0])){ defined=true; break; }
        }
        if (!defined) return false;
    }
    if (via_df && getenv("SMSREC_DF_LOG")){
        static uint32_t seen[4096]; static int nseen;
        uint32_t key = ((uint32_t)t->start << 16) | ret_addr; bool dup=false;
        for (int k=0;k<nseen;k++) if (seen[k]==key){ dup=true; break; }
        if (!dup && nseen<4096){ seen[nseen++]=key;
            fprintf(stderr,"[df] func %04X bank %d: ret %04X -> push %04X (pfx %d op %02X, idx %d of %d) target %04X", t->start, t->bank, ret_addr, t->insns[fidx[0]].addr,
                    t->insns[fidx[0]].insn.prefix, t->insns[fidx[0]].insn.opcode, fidx[0], t->insn_count, *tgt_addr);
            if (found==2) fprintf(stderr," (below: push %04X)", t->insns[fidx[1]].addr);
            fprintf(stderr,"\n"); }
    }
    if (found==2){
        for (int j=fidx[1]-1; j>=0; j--){
            const Z80Insn *ld=&t->insns[j].insn;
            int lr = (ld->prefix==Z80_PFX_NONE)
                   ? (ld->opcode==0x01?0:ld->opcode==0x11?1:ld->opcode==0x21?2:-1)
                   : (((ld->prefix==Z80_PFX_DD||ld->prefix==Z80_PFX_FD)&&ld->opcode==0x21)
                       ?(ld->prefix==Z80_PFX_DD?4:5):-1);
            if (lr==fpreg[1] && ld->imm_bits==16){ *cont_addr=ld->imm; *has_cont=true; break; }
            if (insn_writes_rp(ld, fpreg[1])) break;
        }
    }
    return true;
}

/* ---- stack-shape dataflow (cross-block `push target ; ... ; ret`) ----
 * Golvellius $215F: `ld hl,$23E4 ; push hl ; call ... ; jp z,$2198 / $235B / $2234 / $22CE ;
 * pop hl ; ret`: each direction body ends in a plain RET far from the push (other blocks, calls,
 * balanced push/pop loops in between), so the block-local backward scan above sees nothing and
 * the RET was emitted as a return: the C function returned to its caller with SP 2 too low and
 * $23E4 never ran (screen scroll never finished). This forward analysis records, per instruction,
 * the words this function has pushed (push sites, top last) along every path; a RET reached only
 * with the same non-empty shape is a computed jump to the top word. Conservative: a path stops at
 * any form the codegen treats specially (computed calls, trampolines, push+call, external or
 * indirect jumps), at any unknown SP change, and when the caller's return address is popped;
 * instructions reached by different shapes are UNKNOWN. Used only when the backward scan finds
 * nothing, and only for a constant target (`ld rr,nn ; push rr`). */
#define DF_MAXD 8
typedef struct { int8_t depth; uint8_t hyp, cc; int16_t site[DF_MAXD]; } DfState;   /* depth -2 unvisited, -1 unknown; hyp = reached through a push+call "dropped its return" edge; cc = through a `push cont ; jp cc,T` edge into T */
static int df_find(const TraceResult *t, uint16_t a){
    int lo=0, hi=t->insn_count-1;                 /* insns are in address order */
    while (lo<=hi){ int m=(lo+hi)/2; uint16_t x=t->insns[m].addr; if (x==a) return m; if (x<a) lo=m+1; else hi=m-1; }
    return -1;
}
static bool df_merge(DfState *dst, const DfState *src){
    if (src->depth==-2) return false;
    if (dst->depth==-2){ *dst=*src; return true; }
    if (dst->depth==-1) return false;
    bool same = src->depth==dst->depth;
    for (int k=0; same && k<dst->depth; k++) same = src->site[k]==dst->site[k];
    if (same){ bool ch=false; if (src->hyp && !dst->hyp){ dst->hyp=1; ch=true; } if (src->cc && !dst->cc){ dst->cc=1; ch=true; } return ch; }
    dst->depth=-1; return true;
}
static bool is_pop(const Z80Insn *in){
    if (in->prefix==Z80_PFX_NONE) return in->opcode==0xC1||in->opcode==0xD1||in->opcode==0xE1||in->opcode==0xF1;
    return (in->prefix==Z80_PFX_DD || in->prefix==Z80_PFX_FD) && in->opcode==0xE1;
}
/* -> push-site insn indices on top (site0) and below it (site1, -1 = none) at the RET insns[ri] */
static bool ret_dataflow(const TraceResult *t, int ri, int *site0, int *site1, bool *hyp){
    static const TraceResult *ck_t; static uint16_t ck_start; static int ck_n = -1, ck_ok, ck_bank; static DfState *ck_st;
    static uint32_t ck_sum;
    if (!t->complete) return false;                   /* during tracing: partial, unsorted */
    int n=t->insn_count;
    uint32_t sum=0;
    for (int i=0;i<n;i++) sum = sum*31u + t->insns[i].addr*7u + t->insns[i].insn.opcode + (uint32_t)t->insns[i].insn.prefix*977u;
    if (!(ck_t==t && ck_start==t->start && ck_bank==t->bank && ck_n==n && ck_sum==sum && ck_st)){
        DfState *st = (DfState*)realloc(ck_st, sizeof(DfState)*(size_t)(n>0?n:1));
        if (!st) return false;
        ck_st=st; ck_t=t; ck_start=t->start; ck_bank=t->bank; ck_n=n; ck_sum=sum; ck_ok=0;
        for (int i=0;i<n;i++){ st[i].depth=-2; st[i].hyp=0; st[i].cc=0; }
        int e = df_find(t, t->start);
        if (e<0) return false;
        st[e].depth=0;
        bool changed=true;
        for (int it=0; changed && it<64; it++){
            changed=false;
            for (int i=0;i<n;i++){
                if (st[i].depth==-2) continue;
                DfState s=st[i];
                const Z80Insn *in=&t->insns[i].insn; uint16_t a=t->insns[i].addr;
                if (s.depth>=0){
                    int pr=push_reg(in);
                    if (pr>=0){                       /* also `push cont ; call F`: see the CALL case */
                        if (s.depth<DF_MAXD) s.site[s.depth++]=(int16_t)i; else s.depth=-1;
                    }
                    else if (is_pop(in)) { if (s.depth>0) s.depth--; else s.depth=-1; }
                    else if (in->prefix==Z80_PFX_NONE && (in->opcode==0x33||in->opcode==0x3B||in->opcode==0xF9||in->opcode==0x31||in->opcode==0xE3)) s.depth=-1;
                    else if ((in->prefix==Z80_PFX_DD||in->prefix==Z80_PFX_FD) && (in->opcode==0xF9||in->opcode==0xE3)) s.depth=-1;
                    else if (in->prefix==Z80_PFX_ED && in->opcode==0x7B) s.depth=-1;   /* ld sp,(nn) */
                }
                uint16_t c;
                bool ft=false; int tj=-1;
                DfState alt; int aj=-1;                   /* second successor state (push+call) */
                switch (in->cf){
                case Z80_CF_NONE: case Z80_CF_RET_COND: ft=true; break;
                case Z80_CF_CALL: case Z80_CF_CALL_COND:
                    /* `ld rr,cont ; push rr ; call F` is decided at run time by the codegen: F returned
                       normally (the word is still pushed: fall through) or F dropped its own return
                       and RET'd into cont (the word is consumed: go to cont) */
                    ft=true;
                    if (trace_push_call(t, a, &c) && s.depth>=1){
                        alt=s; alt.depth--; alt.hyp=1; aj=df_find(t, c);
                    }
                    break;
                case Z80_CF_JUMP:
                    if (in->has_target && !trace_computed_call(t, a, &c) && !trace_trampoline_call(t, a, &c)) tj=df_find(t, in->target);
                    break;
                case Z80_CF_JUMP_COND:
                    /* the codegen treats `push cont ; ... ; jp cc,T` as a call only when T is outside
                       this function; to a label of this function it is a plain goto, so the pushed
                       word goes along (Miracle Warriors $9056 `jp c,$90D9` after `ld hl,$9066 ;
                       push hl`: the $90D9 path ends in RETs / tail jumps that resume at $9066) */
                    ft=true;
                    if (in->has_target){
                        tj=df_find(t, in->target);
                        /* a `push cont ; jp cc,T` that is a call once T becomes a function entry:
                           claims made along this edge must not register new entries (PS AGES En
                           bank 32 $85F0 `jp nz,$8748`: $8748 is still inside the trace during
                           discovery, its RET "jumps" to the continuation $85F6) */
                        if (tj>=0 && trace_computed_call(t, a, &c)){ alt=s; alt.cc=1; aj=tj; tj=-1; }
                    }
                    break;
                default: break;
                }
                if (ft){
                    if (i+1<n && t->insns[i+1].addr==(uint16_t)(a+in->length)){ if (df_merge(&st[i+1], &s)) changed=true; }
                }
                if (tj>=0 && df_merge(&st[tj], &s)) changed=true;
                if (aj>=0 && df_merge(&st[aj], &alt)) changed=true;
            }
        }
        ck_ok = !changed;                             /* did not settle: never claim anything */
        {   const char *dd = getenv("SMSREC_DF_DUMP");   /* debug: SMSREC_DF_DUMP=<hex start> */
            if (dd && strtoul(dd, NULL, 16) == t->start)
                for (int i=0;i<n;i++) fprintf(stderr, "[dfdump %04X] %04X cf %d depth %d top %04X\n", t->start, t->insns[i].addr,
                        t->insns[i].insn.cf, st[i].depth, st[i].depth > 0 ? t->insns[st[i].site[st[i].depth-1]].addr : 0);
        }
    }
    if (!ck_ok || ri<0 || ri>=n) return false;
    const DfState *s=&ck_st[ri];
    if (s->depth<1) return false;
    *site0=s->site[s->depth-1]; *site1 = s->depth>=2 ? s->site[s->depth-2] : -1; *hyp = s->hyp != 0;
    g_df_cc = s->cc != 0;
    return true;
}

/* A jump (jp / jp cc) to ANOTHER function while this function's own constant continuation is on
 * the stack (`ld rr,cont ; push rr ; ...` in other blocks, found by the stack dataflow): the callee's
 * RET resumes at cont, so it is a call with continuation, not a tail jump. Miracle Warriors' sound
 * driver $8F60: `ld hl,$9066 ; push hl ; sub $F0 ; jp c,$90D9` and the $90D9 path ends in
 * `jp $947D` (PSG) / `jp $8EEA` (FM), whose RETs go to $9066 (the command loop). As a tail jump the
 * whole function returned to its caller with SP 2 too low (`[stack] call at 0x9380`, user report:
 * sound $9F after a battle). The same run-time contract as `push cont ; jp T`. */
bool trace_tail_jump_cont(const TraceResult *t, uint16_t jp_addr, uint16_t *cont_addr){
    int ri=df_find(t, jp_addr);
    if (ri<0) return false;
    const Z80Insn *in=&t->insns[ri].insn;
    if (!(in->cf==Z80_CF_JUMP || in->cf==Z80_CF_JUMP_COND) || !in->has_target) return false;
    if (df_find(t, in->target)>=0) return false;      /* a goto inside this function */
    uint16_t c;
    if (trace_computed_call(t, jp_addr, &c) || trace_trampoline_call(t, jp_addr, &c)) return false;
    int s0, s1; bool hyp=false;
    if (!ret_dataflow(t, ri, &s0, &s1, &hyp) || hyp) return false;
    int preg=push_reg(&t->insns[s0].insn);
    for (int j=s0-1; j>=0; j--){                      /* the pushed value: a constant load in the push's block */
        const Z80Insn *ld=&t->insns[j].insn;
        int lr = (ld->prefix==Z80_PFX_NONE)
               ? (ld->opcode==0x01?0:ld->opcode==0x11?1:ld->opcode==0x21?2:-1)
               : (((ld->prefix==Z80_PFX_DD||ld->prefix==Z80_PFX_FD)&&ld->opcode==0x21)
                   ?(ld->prefix==Z80_PFX_DD?4:5):-1);
        if (lr==preg && ld->imm_bits==16){ *cont_addr=ld->imm; return *cont_addr < 0xC000; }
        if (insn_writes_rp(ld, preg)) return false;
        if ((uint16_t)(t->insns[j].addr + ld->length) != t->insns[j+1].addr) return false;
    }
    return false;
}

/* Does the code after T's `push rr` (at `a`, bank sb for slot-2 addresses) take that word off the stack
 * again itself? A straight-line walk (jumps followed, conditional branches fall through, calls are
 * balanced): a `pop` at the pushed word's depth = the push was only a save (Phantasy Star LABEL_3A68:
 * `push bc ; ... ; pop bc ; djnz ; ret` copies B rows), so `ld bc,n ; jp T` is a tail jump, not a call
 * returning to n. RET / JP (HL) / anything that moves SP otherwise / 64 instructions = not shown (false). */
static bool pops_pushed_word(const SmsRom *rom, uint16_t a, int sb){
    int depth=0;
    for (int n=0; n<64; n++){
        int bank = (a>>14)==2 ? sb : (a>>14);
        if (bank<2 && (a>>14)==2) return false;          /* slot 2 reached from fixed code: bank unknown */
        size_t off = rom_z80_to_offset(rom, a, bank);
        if (off==SIZE_MAX || off>=rom->size) return false;
        uint8_t buf[4]; for (int k=0;k<4;k++) buf[k]=rom_read_offset(rom, off+(size_t)k);
        Z80Insn in; z80_decode(buf,4,a,&in);
        if (in.illegal || in.is_halt) return false;
        bool idx = in.prefix==Z80_PFX_DD || in.prefix==Z80_PFX_FD;
        if (in.prefix==Z80_PFX_NONE || idx){
            uint8_t op=in.opcode;
            if (op==0xC1 || op==0xD1 || op==0xF1 || op==0xE1){            /* pop */
                if (idx && op!=0xE1) return false;
                if (depth==0) return true;
                depth--;
            } else if (op==0xC5 || op==0xD5 || op==0xF5 || op==0xE5){     /* push */
                if (idx && op!=0xE5) return false;
                depth++;
            } else if (op==0x33 || op==0x3B || op==0xF9 || op==0xE3 || (op==0x31 && !idx))
                return false;                                          /* inc / dec / ld sp, ex (sp) */
        } else if (in.prefix==Z80_PFX_ED && in.opcode==0x7B) return false;   /* ld sp,(nn) */
        if (in.cf==Z80_CF_RET || (in.cf==Z80_CF_JUMP && !in.has_target)) return false;
        if (in.cf==Z80_CF_JUMP){ a=in.target; continue; }
        a=(uint16_t)(a+in.length);
    }
    return false;
}

bool trace_trampoline_call(const TraceResult *t, uint16_t jp_addr, uint16_t *cont_addr){
    if (!t->rom) return false;
    int ji=-1; for (int i=0;i<t->insn_count;i++) if (t->insns[i].addr==jp_addr){ ji=i; break; }
    if (ji<0) return false;
    const Z80Insn *jp=&t->insns[ji].insn;
    if (jp->cf!=Z80_CF_JUMP || !jp->has_target) return false;
    /* first instruction at the jump target must be `push rr` */
    uint16_t T=jp->target;
    int start_slot = t->start >> 14, slot = T >> 14;
    int sb = (slot==start_slot && t->bank>=0) ? t->bank : slot;
    size_t off = rom_z80_to_offset(t->rom, T, sb);
    if (off==SIZE_MAX || off>=t->rom->size) return false;
    uint8_t buf[4]; for (int k=0;k<4;k++) buf[k]=rom_read_offset(t->rom, off+(size_t)k);
    Z80Insn ti; z80_decode(buf,4,T,&ti);
    int preg=-1;
    if (!ti.illegal){
        if (ti.prefix==Z80_PFX_NONE){
            if      (ti.opcode==0xC5) preg=0;
            else if (ti.opcode==0xD5) preg=1;
            else if (ti.opcode==0xE5) preg=2;
        } else if ((ti.prefix==Z80_PFX_DD || ti.prefix==Z80_PFX_FD) && ti.opcode==0xE5)
            preg=(ti.prefix==Z80_PFX_DD)?4:5;
    }
    if (preg<0) return false;
    if (pops_pushed_word(t->rom, (uint16_t)(T + ti.length), sb)) return false;   /* a save, not a return address */
    /* walk back through the contiguous block to the `ld preg,nn16` that fed it */
    for (int i=ji-1; i>=0; i--){
        const TracedInsn *cur=&t->insns[i], *nxt=&t->insns[i+1];
        if ((uint16_t)(cur->addr + cur->insn.length) != nxt->addr) return false;  /* left the block */
        const Z80Insn *in=&cur->insn;
        if (in->cf!=Z80_CF_NONE) return false;
        int lr = (in->prefix==Z80_PFX_NONE)
               ? (in->opcode==0x01?0:in->opcode==0x11?1:in->opcode==0x21?2:-1)
               : (((in->prefix==Z80_PFX_DD||in->prefix==Z80_PFX_FD)&&in->opcode==0x21)
                   ?(in->prefix==Z80_PFX_DD?4:5):-1);
        if (lr==preg && in->imm_bits==16){ *cont_addr=in->imm; return true; }
        if (insn_writes_rp(in, preg)) return false;
    }
    return false;
}
/* True for the computed-jump opcodes JP (HL)/(IX)/(IY). */
static bool is_computed_jp(const Z80Insn *in){
    return in->cf==Z80_CF_JUMP && !in->has_target && in->opcode==0xE9;
}

/* ---- data intervals (accepted jump tables) the tracer must NOT decode as code.
 * A jump table's pointer bytes often sit between the dispatcher and its first
 * target (idiom A); without this, a fall-through or mis-aligned trace would
 * decode the pointer data as instructions. Populated by jump-table detection. */
static struct { uint16_t lo, hi; int bank; } g_data_iv[512];
static int g_data_iv_n;
static void mark_data(uint16_t lo, uint16_t hi, int bank){
    for (int i=0;i<g_data_iv_n;i++)
        if (g_data_iv[i].lo==lo && g_data_iv[i].hi==hi && g_data_iv[i].bank==bank) return;
    if (g_data_iv_n < (int)(sizeof(g_data_iv)/sizeof(g_data_iv[0]))){
        g_data_iv[g_data_iv_n].lo=lo; g_data_iv[g_data_iv_n].hi=hi;
        g_data_iv[g_data_iv_n].bank=bank; g_data_iv_n++;
    }
}
static bool in_data_iv(uint16_t a, int bank){
    for (int i=0;i<g_data_iv_n;i++)
        if (a>=g_data_iv[i].lo && a<g_data_iv[i].hi &&
            (g_data_iv[i].bank<0 || bank<0 || g_data_iv[i].bank==bank)) return true;
    return false;
}

/* Diagnostic: env SMSREC_TRUNC_LOG=1 prints every point where a trace stops on data/illegal bytes
 * (usually a call to a routine that never returns, or an untracked computed flow). */
static void trunc_log(uint16_t start, int bank, uint16_t pc, const char *why){
    static int on = -1; if (on < 0){ const char *e = getenv("SMSREC_TRUNC_LOG"); on = (e && *e && *e != '0'); }
    if (on) fprintf(stderr, "[trunc] func %04X bank %d stops at %04X (%s)\n", start, bank, pc, why);
}
void trace_function(const SmsRom *rom, uint16_t start, int bank,
                    const uint16_t *entries, int entry_count, TraceResult *out){
    memset(out,0,sizeof(*out));
    out->start=start;
    out->rom=rom; out->bank=bank;
    int start_slot = start >> 14;
    /* simple worklist of pending addresses within this function */
    uint16_t stack[4096]; int sp=0;
    stack[sp++]=start;
    while (sp>0){
        uint16_t pc=stack[--sp];
        if (insns_have(out,pc)) continue;
        /* ROM bank for pc's slot: addresses in the entry's own slot read under
         * the entry bank (so e.g. a bank-3 slot-1 function at $4006 decodes ROM
         * $C006); other slots use the default reset mapping (slot i = bank i). */
        int slot = pc >> 14;
        int slot_bank = (slot == start_slot && bank >= 0) ? bank : slot;
        if (in_data_iv(pc, slot_bank)){ out->truncated=true; trunc_log(start,bank,pc,"jump-table data"); continue; }  /* jump-table data, not code */
        size_t off = rom_z80_to_offset(rom, pc, slot_bank);
        if (off==SIZE_MAX || off>=rom->size){ out->truncated=true; trunc_log(start,bank,pc,"unmapped"); continue; }
        uint8_t buf[4];
        for (int k=0;k<4;k++) buf[k]=rom_read_offset(rom,off+(size_t)k);
        Z80Insn in;
        z80_decode(buf,4,pc,&in);
        if (in.illegal){ out->truncated=true; trunc_log(start,bank,pc,"illegal opcode"); continue; }
        insns_add(out,pc,&in);

        /* intra-function jumps -> labels + follow; external targets ignored */
        if ((in.cf==Z80_CF_JUMP || in.cf==Z80_CF_JUMP_COND) && in.has_target){
            /* A jump across a 16 KB mapper slot is never intra-function: the target's
             * bank is decided by mapper writes the tracer doesn't model here (e.g.
             * Phantasy Star `ld hl,$FFFF ; ld (hl),12 ; jp $8043`). Decoding it under
             * the default slot bank inlines the wrong bank's bytes. Leave it external
             * so discovery registers the right (bank,addr) entry and codegen emits a
             * bank-resolved tail call. */
            bool cross_slot = (in.target >> 14) != (pc >> 14);
            /* `ld rr,cont ; push rr ; jp T` is a call to T with an explicit return
             * address (Phantasy Star's sound driver: `ld bc,+ ; push bc ; jp $8867`).
             * T is external and its `ret` resumes at `cont`; follow `cont`, not T. */
            uint16_t jcont;
            bool ext_cond = in.cf==Z80_CF_JUMP_COND && (cross_slot || is_entry_addr(entries,entry_count,in.target));
            if (ext_cond && trace_computed_call(out, pc, &jcont)){
                /* `ld rr,cont ; push rr ; ... ; jp cc,T` with T external: also follow cont */
                if (jcont < 0xC000 && !is_entry_addr(entries,entry_count,jcont)){
                    labels_add(out,jcont);
                    if (sp<(int)(sizeof(stack)/sizeof(stack[0]))) stack[sp++]=jcont;
                }
            } else
            if (in.cf==Z80_CF_JUMP && (trace_computed_call(out, pc, &jcont) || trace_trampoline_call(out, pc, &jcont))){
                if (jcont < 0xC000 && !is_entry_addr(entries,entry_count,jcont)){
                    labels_add(out,jcont);
                    if (sp<(int)(sizeof(stack)/sizeof(stack[0]))) stack[sp++]=jcont;
                }
            } else
            if (!cross_slot && !is_entry_addr(entries,entry_count,in.target)){
                labels_add(out,in.target);
                if (sp<(int)(sizeof(stack)/sizeof(stack[0]))) stack[sp++]=in.target;
            }
        }
        /* `ld rr,cont ; push rr ; call F` (F drops its return address): follow cont */
        if ((in.cf==Z80_CF_CALL || in.cf==Z80_CF_CALL_COND) && in.has_target){
            uint16_t pc2;
            if (trace_push_call(out, pc, &pc2) && pc2 < 0xC000 && !is_entry_addr(entries,entry_count,pc2)){
                labels_add(out,pc2);
                if (sp<(int)(sizeof(stack)/sizeof(stack[0]))) stack[sp++]=pc2;
            }
        }
        /* `push target [; push cont-below] ; ret` = computed jump/call: follow cont */
        if (in.cf==Z80_CF_RET || in.cf==Z80_CF_RET_COND){
            uint16_t rc; bool hc=false;
            if (trace_ret_jump(out, pc, &rc, &hc) && hc && rc < 0xC000 && !is_entry_addr(entries,entry_count,rc)){
                labels_add(out,rc);
                if (sp<(int)(sizeof(stack)/sizeof(stack[0]))) stack[sp++]=rc;
            }
        }
        /* computed CALL (push ret; jp (hl)) -> follow the continuation */
        if (is_computed_jp(&in)){
            uint16_t cont;
            if (trace_computed_call(out, pc, &cont) &&
                cont < 0xC000 && !is_entry_addr(entries,entry_count,cont)){
                labels_add(out,cont);
                if (sp<(int)(sizeof(stack)/sizeof(stack[0]))) stack[sp++]=cont;
            }
        }
        /* fall-through */
        if (z80_cf_falls_through(in.cf) && !in.is_halt){
            uint16_t next=(uint16_t)(pc+in.length);
            /* Unrolled block-I/O runs (outi x128, entered at computed offsets) have every
             * instruction registered as an entry: stop at the next entry (codegen emits a tail
             * call) instead of inlining the whole remaining run into every entry (O(n^2) code). */
            if (z80_is_blockio_single(&in) && is_entry_addr(entries,entry_count,next)) continue;
            if (sp<(int)(sizeof(stack)/sizeof(stack[0]))) stack[sp++]=next;
        } else if (in.is_halt){
            uint16_t next=(uint16_t)(pc+in.length);
            if (sp<(int)(sizeof(stack)/sizeof(stack[0]))) stack[sp++]=next;
        }
    }
    /* sort insns by address (simple insertion sort; functions are small) */
    for (int i=1;i<out->insn_count;i++){
        TracedInsn key=out->insns[i]; int j=i-1;
        while (j>=0 && out->insns[j].addr>key.addr){ out->insns[j+1]=out->insns[j]; j--; }
        out->insns[j+1]=key;
    }
    out->complete=true;
}
void trace_free(TraceResult *t){ free(t->insns); free(t->labels); memset(t,0,sizeof(*t)); }
bool trace_is_label(const TraceResult *t, uint16_t addr){
    for (int i=0;i<t->label_count;i++) if (t->labels[i]==addr) return true;
    return false;
}

/* ---- discovery: collect all CALL/tail-jump targets as entries ---- */
static bool in_blacklist(const uint16_t *bl,int n,uint16_t a){
    for (int i=0;i<n;i++) if (bl[i]==a) return true;
    return false;
}

/* ===================== automatic jump-table detection ===================== *
 * Z80 indexed dispatch ends in `jp (hl)` after reading a 16-bit LE pointer from
 * a table: `... ld rr,base ; ... add hl,rr ; ld r,(hl) ; inc hl ; ld h,(hl) ;
 * ld l,r ; jp (hl)`. We recover (base,stride,index-range) by symbolically
 * simulating the dispatch basic block, then read exactly the number of entries
 * the index range PROVES; if the range can't be proven we fall back to the
 * dense physical-layout count = (first_forward_target - base)/stride. Bounding
 * by the index DOMAIN (not target validity) is essential on Z80 — almost every
 * byte decodes, so "walk until illegal target" never terminates. */
#define JT_HARDCAP 256
#define JT_MIN_ENTRIES 2

typedef struct {
    bool     matched;   /* dispatch idiom recognized; base/iscale valid */
    uint16_t base;      /* table base to read entries from (index lower bound folded in) */
    int      iscale;    /* index scale (bytes of address per index unit): hl = base+index*iscale */
    bool     proven;    /* index range proven -> count exact */
    int      count;     /* proven entry count */
} JtDetect;
#define JT_STRIDE 2     /* 16-bit LE pointer per entry (always, for this idiom) */

/* The 4-instruction pointer-load tail before `jp (hl)` at insns[k]; returns the
 * index of the `ld r,(hl)` (where HL == table pointer), or -1 if not the idiom. */
static int jt_terminal_load(const TraceResult *t, int k){
    if (k < 4) return -1;
    /* Walk back from the insn before jp(hl), skipping HL-neutral fillers (a
     * handler commonly preloads a parameter, e.g. `ld a,(de)`, between the
     * pointer load and the jp), to find the `ld l,r` that ends the load. The
     * skip stops at the first HL-writer (the candidate ld l,r) and requires
     * byte-contiguity throughout, so it can never wander across a branch. */
    int i = k-1;
    uint16_t expect_next = t->insns[k].addr;
    while (i >= 0){
        const TracedInsn *c=&t->insns[i];
        if (c->insn.prefix) return -1;
        if ((uint16_t)(c->addr+c->insn.length)!=expect_next) return -1;  /* not contiguous */
        if (insn_writes_rp(&c->insn,2)) break;     /* first HL-writer = candidate ld l,r */
        expect_next = c->addr;
        i--;
    }
    if (i < 3) return -1;
    const TracedInsn *l1=&t->insns[i], *l2=&t->insns[i-1];
    const TracedInsn *l3=&t->insns[i-2], *l4=&t->insns[i-3];
    if (l2->insn.prefix||l3->insn.prefix||l4->insn.prefix) return -1;
    if ((uint16_t)(l4->addr+l4->insn.length)!=l3->addr) return -1;
    if ((uint16_t)(l3->addr+l3->insn.length)!=l2->addr) return -1;
    if ((uint16_t)(l2->addr+l2->insn.length)!=l1->addr) return -1;
    if (l3->insn.opcode!=0x23) return -1;       /* inc hl   */
    if (l2->insn.opcode!=0x66) return -1;       /* ld h,(hl)*/
    uint8_t lo=l1->insn.opcode, hi=l4->insn.opcode;  /* ld l,r  / matching ld r,(hl) */
    bool pair=(lo==0x6F&&hi==0x7E)||(lo==0x69&&hi==0x4E)||(lo==0x68&&hi==0x46)||
              (lo==0x6A&&hi==0x56)||(lo==0x6B&&hi==0x5E);
    return pair ? i-3 : -1;
}

/* Unconditional control-flow terminator: the dispatch block cannot have begun
 * before the prior routine ended here, so the contiguous back-walk must stop
 * (code before it belongs to a different path and commonly clobbers the index). */
static bool insn_is_uncond_terminator(const Z80Insn *in){
    switch (in->prefix){
    case Z80_PFX_NONE:
        return in->opcode==0xC9 /*ret*/ || in->opcode==0xC3 /*jp nn*/ ||
               in->opcode==0x18 /*jr d*/ || in->opcode==0xE9 /*jp (hl)*/;
    case Z80_PFX_ED:
        return in->opcode==0x45 /*retn*/ || in->opcode==0x4D /*reti*/;
    case Z80_PFX_DD: case Z80_PFX_FD:
        return in->opcode==0xE9 /*jp (ix/iy)*/;
    default: return false;
    }
}

/* Symbolically simulate the dispatch basic block to recover base+index*stride
 * and the proven index range. */
static JtDetect detect_jump_table(const TraceResult *t, int k){
    JtDetect r; memset(&r,0,sizeof r);
    int loadidx = jt_terminal_load(t, k);
    if (loadidx < 0) return r;
    /* Walk back over the contiguous instruction run feeding the dispatch (a
     * bounded window; not stopping at intra-block labels — the index commonly
     * survives a `jr`/`ex af,af'` between its load and the table fetch). The
     * forward sim starts from all-unknown, so only the most recent defs of the
     * base/index matter; the dense self-bound + target guards catch any noise. */
    int bstart = loadidx;
    int window = 0;
    while (bstart > 0 && window < 64){
        const TracedInsn *p=&t->insns[bstart-1], *c=&t->insns[bstart];
        if ((uint16_t)(p->addr+p->insn.length)!=c->addr) break;   /* not contiguous */
        if (insn_is_uncond_terminator(&p->insn)) break;           /* prior routine ended here */
        bstart--; window++;
    }
    /* HL = base + (has_index ? index*scale : 0) */
    struct { bool known, has_index; int scale; uint16_t base; } hl = {0,0,0,0};
    bool de_c=false, bc_c=false; uint16_t de_v=0, bc_v=0;
    bool c_idx=false, b_zero=false, e_idx=false, d_zero=false, h_zero=false;
    /* A starts as a candidate index: dispatchers commonly receive the table
     * index in A from the caller (e.g. `sub bias ; ld hl,base ; add a,a ; ld c,a
     * ; ld b,0 ; add hl,bc`) with no in-block `ld a,(...)`. The handlers below
     * downgrade A to non-index the moment it is loaded with a constant (`ld a,n`)
     * or clobbered, so this stays precise; the strict pointer-load terminal and
     * the table self-bound gate out false matches. */
    bool a_idx=true; int ilo=0, ihi=255; bool ibounded=false;
    bool ap_idx=false; int ap_lo=0, ap_hi=255; bool ap_bounded=false;  /* shadow AF' */
    bool has_cp=false; int cpv=0;
    for (int j=bstart;j<loadidx;j++){
        const Z80Insn *in=&t->insns[j].insn;
        if (in->prefix!=Z80_PFX_NONE){
            /* Indexed object-state loads are indexes too. Treating LD A,(IX+d)
             * as an opaque A clobber discarded otherwise proven ROM tables. */
            if((in->prefix==Z80_PFX_DD || in->prefix==Z80_PFX_FD) && in->opcode==0x7e){
                a_idx=true;ilo=0;ihi=255;ibounded=false;has_cp=false;
            } else if(insn_clobbers_a(in)) a_idx=false;
            continue;
        }
        uint8_t op=in->opcode;
        switch (op){
        case 0x08: {                                              /* ex af,af' : swap index status */
            bool ti=a_idx; int tl=ilo,th=ihi; bool tb=ibounded;
            a_idx=ap_idx; ilo=ap_lo; ihi=ap_hi; ibounded=ap_bounded;
            ap_idx=ti; ap_lo=tl; ap_hi=th; ap_bounded=tb; has_cp=false; break;
        }
        case 0x3A: case 0x0A: case 0x1A: case 0x7E:                /* ld a,(...) : load index */
            a_idx=true; ilo=0; ihi=255; ibounded=false; has_cp=false; break;
        case 0x3E: a_idx=false; has_cp=false; break;              /* ld a,n */
        case 0xFE: has_cp=true; cpv=(uint8_t)in->imm; break;      /* cp n */
        case 0x30: case 0xD2:                                     /* jr/jp nc : fallthrough A<cpv */
            if (has_cp && a_idx){ if (cpv-1<ihi) ihi=cpv-1; ibounded=true; } has_cp=false; break;
        case 0x38: case 0xDA:                                     /* jr/jp c : fallthrough A>=cpv */
            if (has_cp && a_idx){ if (cpv>ilo) ilo=cpv; } has_cp=false; break;
        case 0xD6: if (a_idx){ ilo-=(uint8_t)in->imm; ihi-=(uint8_t)in->imm; if (ilo<0) ilo=0; } break; /* sub n */
        case 0xE6: if (a_idx){ ilo=0; ihi=(uint8_t)in->imm; ibounded=true; } break;   /* and n */
        case 0x3D: if (a_idx){ ilo--; ihi--; if (ilo<0) ilo=0; } break;               /* dec a */
        case 0x3C: if (a_idx){ ilo++; ihi++; } break;                                 /* inc a */
        case 0x87:                                                /* add a,a : index *= 2 (A holds 2*index) */
            if (a_idx){ ilo*=2; ihi*=2; if (ihi>255) ihi=255; if (ilo>255) ilo=255; }
            has_cp=false; break;
        case 0x4F: c_idx=a_idx; break;                            /* ld c,a */
        case 0x06: b_zero=((uint8_t)in->imm==0); break;           /* ld b,n */
        case 0x5F: e_idx=a_idx; break;                            /* ld e,a */
        case 0x16: d_zero=((uint8_t)in->imm==0); break;           /* ld d,n */
        case 0x26: h_zero=((uint8_t)in->imm==0); break;           /* ld h,n */
        case 0x6F: if (h_zero&&a_idx){ hl.known=1;hl.has_index=1;hl.scale=1;hl.base=0; } else hl.known=0; break; /* ld l,a */
        case 0x69: if (h_zero&&c_idx){ hl.known=1;hl.has_index=1;hl.scale=1;hl.base=0; } else hl.known=0; break; /* ld l,c */
        case 0x21: hl.known=1; hl.has_index=0; hl.scale=0; hl.base=in->imm; break;     /* ld hl,nn */
        case 0x11: de_c=1; de_v=in->imm; e_idx=0; break;                               /* ld de,nn */
        case 0x01: bc_c=1; bc_v=in->imm; c_idx=0; b_zero=((in->imm>>8)==0); break;     /* ld bc,nn */
        case 0x29: if (hl.known){ hl.base=(uint16_t)(hl.base*2); hl.scale*=2; } break; /* add hl,hl */
        case 0x19: if (hl.known){ if (e_idx&&d_zero){ hl.has_index=1; hl.scale+=1; }   /* add hl,de */
                                  else if (de_c) hl.base=(uint16_t)(hl.base+de_v); else hl.known=0; } break;
        case 0x09: if (hl.known){ if (c_idx&&b_zero){ hl.has_index=1; hl.scale+=1; }   /* add hl,bc */
                                  else if (bc_c) hl.base=(uint16_t)(hl.base+bc_v); else hl.known=0; } break;
        case 0x23: if (hl.known) hl.base++; break;                /* inc hl */
        case 0x2B: if (hl.known) hl.base--; break;                /* dec hl */
        default: if (insn_clobbers_a(in)) a_idx=false; break;
        }
    }
    if (!hl.known || !hl.has_index || hl.scale<1) return r;
    r.matched=true; r.base=hl.base; r.iscale=hl.scale;
    /* Entries are JT_STRIDE bytes apart; an index unit advances the address by
     * hl.scale bytes, so it steps (JT_STRIDE/hl.scale) index units per entry.
     * Proven count = number of entries the index range spans. */
    if (ibounded && ihi>=ilo && ihi<256){
        int span = (ihi-ilo)*hl.scale;                   /* address span of the range */
        if (span>=0 && (span % JT_STRIDE)==0){
            int cnt = span/JT_STRIDE + 1;
            if (cnt>=JT_MIN_ENTRIES && cnt<=JT_HARDCAP){
                r.base   = (uint16_t)(hl.base + ilo*hl.scale);  /* fold lower bound into base */
                r.count  = cnt;
                r.proven = true;
            }
        }
    }
    return r;
}

/* Read a table's entries and seed each target as a function entry. Returns the
 * number of newly-seeded entries. */
static int ff_seed_jt(const SmsRom *rom, FuncList *fl, const TraceResult *t, int k,
                      const BankState *bs, const uint16_t *bl, int bln){
    JtDetect d = detect_jump_table(t, k);
    if (!d.matched || d.iscale<1) return 0;
    if (d.base >= 0xC000) return 0;                       /* table in RAM: bail */
    int tslot = d.base >> 14;
    if (!bs->known[tslot]) return 0;                      /* table bank runtime-unknown */
    int tbank = (d.base < 0x0400) ? 0 : bs->slot[tslot];  /* bank holding the table bytes */

    uint16_t ptr[JT_HARDCAP]; int navail=0;
    uint16_t min_fwd=0xFFFF; bool have_fwd=false;
    uint16_t code_end=0; bool have_code_end=false;        /* first known-code addr > base */
    int want = d.proven ? d.count : JT_HARDCAP;
    for (int e=0; e<want && e<JT_HARDCAP; e++){
        uint16_t ea=(uint16_t)(d.base + e*JT_STRIDE);     /* 16-bit pointers: stride 2 */
        if (!d.proven && e>0 && have_fwd && ea >= min_fwd) break;  /* dense: reached first target */
        /* dense: the table cannot extend across an address that is itself known
         * code (a discovered dispatcher/handler) — common when pointer tables
         * are interleaved with code. Bound the table there. */
        if (!d.proven && e>0 && funclist_has_code(fl, ea,tbank)){ code_end=ea; have_code_end=true; break; }
        size_t off=rom_z80_to_offset(rom, ea, tbank);
        if (off==SIZE_MAX || off+1>=rom->size) break;
        uint16_t T=(uint16_t)(rom_read_offset(rom,off) | (rom_read_offset(rom,off+1)<<8));
        /* A dispatch handler can never live in RAM ($C000+); the first RAM-valued
         * entry is the table terminator (bytes past the real table read as
         * pointers). navail stops here and the count>navail clamp below tightens
         * both dense and proven tables to the genuine length. */
        if (T >= 0xC000) break;
        ptr[e]=T; navail=e+1;
        if ((T>>14)==tslot && T>d.base && T<min_fwd){ min_fwd=T; have_fwd=true; }
    }
    int count = d.proven ? d.count : 0;
    if (!d.proven){
        uint16_t bound = min_fwd;
        if (have_code_end && (!have_fwd || code_end < bound)) bound = code_end;  /* code wins if nearer */
        if (bound==0xFFFF || bound<=d.base) return 0;     /* no self-bound -> not a dense table */
        count = (bound - d.base)/JT_STRIDE;
        if (count<JT_MIN_ENTRIES || count>JT_HARDCAP) return 0;
    }
    if (count > navail) count = navail;
    /* A proven index bound (e.g. `cp E4`) can claim more entries than physically
     * fit: the first forward target is the start of handler CODE, so the table
     * cannot extend into or past it without overlapping that handler. Clamp the
     * entry count there so the handler is never mis-marked as table data. (Dense
     * tables already bound at min_fwd, so this only ever tightens proven ones.) */
    if (have_fwd){
        int maxcount = (int)(((uint16_t)(min_fwd - d.base)) / JT_STRIDE);
        if (maxcount < count) count = maxcount;
    }
    if (count < JT_MIN_ENTRIES) return 0;

    int seeded=0;
    for (int e=0;e<count;e++){
        uint16_t T=ptr[e];
        if (T>=0xC000) continue;                          /* RAM target: not code */
        if (in_blacklist(bl,bln,T)) continue;
        int b;
        if (!bankstate_target(bs,T,&b)) continue;         /* defer runtime-unknown bank */
        if (funclist_find(fl,T,b)<0){ funclist_add(fl,T,b,NULL,FUNC_SRC_TABLE,true); seeded++; }
    }
    mark_data(d.base, (uint16_t)(d.base + count*JT_STRIDE), tbank);  /* table bytes are data, not code */
    if (seeded>0)
        printf("[SmsRecomp]   jt @%04X: base=%04X bank=%d count=%d %s (+%d new)\n",
               t->insns[k].addr, d.base, tbank, count,
               d.proven?"proven":"dense", seeded);
    return seeded;
}

/* ---- RAM dispatch-vector discovery ----
 * Sonic's engine installs per-state handler addresses into fixed RAM slots and
 * dispatches indirectly: `ld hl,IMM ; ld (slot),hl` to install, then `ld hl,
 * (slot) ; jp (hl)` to run. Static CALL/JP tracing can't follow the indirection
 * (the target is only in RAM at runtime), so the handlers were dispatch misses.
 * We recover them in two monotonic facts, both proven from ROM (PRINCIPLES #16):
 *   1. A `jp (hl)` whose HL was last loaded by `ld hl,(nn)` with nn in RAM proves
 *      nn is a DISPATCH SLOT (an indirect jump vector).
 *   2. A `ld (nn),rr` into a dispatch slot, whose rr was last loaded with a code-
 *      address immediate, installs that immediate as a handler -> seed it.
 * Precision: only immediates provably installed into provably-dispatched slots
 * are seeded; a plain `ld hl,imm` to a data pointer is never touched. */
static uint16_t g_disp_slot[256];
static int g_disp_slot_n;
static bool is_disp_slot(uint16_t a){
    for (int i=0;i<g_disp_slot_n;i++) if (g_disp_slot[i]==a) return true;
    return false;
}
static bool add_disp_slot(uint16_t a){
    if (is_disp_slot(a)) return false;
    if (g_disp_slot_n < (int)(sizeof g_disp_slot/sizeof g_disp_slot[0])){
        g_disp_slot[g_disp_slot_n++]=a; return true;
    }
    return false;
}
/* Byte-contiguous back-walk from insn k to the most recent writer of HL; if that
 * writer is `ld hl,(nn)` (op 0x2A) with nn in RAM, register nn as a dispatch slot.
 * Returns true if a NEW slot was registered. */
static bool detect_disp_slot(const TraceResult *t, int k){
    int i=k-1; uint16_t exp=t->insns[k].addr;
    while (i>=0){
        const TracedInsn *c=&t->insns[i];
        if ((uint16_t)(c->addr+c->insn.length)!=exp) return false;   /* not contiguous */
        if (insn_writes_rp(&c->insn,2)){                              /* first HL writer */
            const Z80Insn *in=&c->insn;
            if (in->prefix==Z80_PFX_NONE && in->opcode==0x2A &&
                in->imm_bits==16 && in->imm>=0xC000)
                return add_disp_slot((uint16_t)in->imm);
            return false;
        }
        exp=c->addr; i--;
    }
    return false;
}
/* At a `ld (nn),rr` store into a known dispatch slot, recover the code-address
 * immediate last loaded into rr (by `ld rr,imm`) and seed it as a handler entry.
 * Returns the number of newly-seeded entries (0 or 1). */
static int seed_vector_install(const SmsRom *rom, FuncList *fl, const TraceResult *t,
                               int k, const BankState *bs, const uint16_t *bl, int bln){
    const Z80Insn *st=&t->insns[k].insn;
    int preg; uint8_t ldop;
    if (st->prefix==Z80_PFX_NONE && st->opcode==0x22){ preg=2; ldop=0x21; }       /* ld (nn),hl */
    else if (st->prefix==Z80_PFX_ED && st->opcode==0x43){ preg=0; ldop=0x01; }    /* ld (nn),bc */
    else if (st->prefix==Z80_PFX_ED && st->opcode==0x53){ preg=1; ldop=0x11; }    /* ld (nn),de */
    else return 0;
    if (st->imm_bits!=16 || !is_disp_slot((uint16_t)st->imm)) return 0;
    int i=k-1; uint16_t exp=t->insns[k].addr;
    while (i>=0){
        const TracedInsn *c=&t->insns[i];
        if ((uint16_t)(c->addr+c->insn.length)!=exp) return 0;        /* not contiguous */
        const Z80Insn *in=&c->insn;
        if (in->prefix==Z80_PFX_NONE && in->opcode==ldop && in->imm_bits==16){
            uint16_t imm=(uint16_t)in->imm;
            if (imm>=0xC000) return 0;                                /* RAM target: not code */
            if (in_blacklist(bl,bln,imm)) return 0;
            int b;
            if (!bankstate_target(bs,imm,&b)) return 0;               /* defer runtime-unknown bank */
            if (funclist_find(fl,imm,b)<0){
                funclist_add(fl,imm,b,NULL,FUNC_SRC_TABLE,true); return 1;
            }
            return 0;
        }
        if (insn_writes_rp(in,preg)) return 0;                        /* rr redefined otherwise: give up */
        exp=c->addr; i--;
    }
    return 0;
}

/* A jp-island (trampoline) table: a maximal run of `C3 nn nn` (jp absolute)
 * instructions. Hand-written dispatchers index it by base+i*3 and jp into it,
 * and individual islands are also CALLed directly across banks. A run of many
 * jp-absolute triples is an unmistakable signature (random data is ~1/256 per
 * byte), and the `ld rr,imm` that points at it proves the table is referenced.
 * Each island's jp-target is a function entry. The island bytes stay CODE (each
 * is a valid jp), so they are NOT marked as data. Triggered on `ld rr,imm`. */
#define JPISLAND_MIN 4
static int seed_jp_island(const SmsRom *rom, FuncList *fl, uint16_t tbl,
                          const BankState *bs, const uint16_t *bl, int bln){
    if (tbl >= 0xC000) return 0;                          /* RAM: not a ROM table */
    int tslot = tbl >> 14;
    if (!bs->known[tslot]) return 0;                      /* table bank runtime-unknown */
    int tbank = (tbl < 0x0400) ? 0 : bs->slot[tslot];
    int n=0;                                              /* count the C3-triple run */
    for (;; n++){
        uint16_t ea=(uint16_t)(tbl + n*3);
        if ((ea>>14)!=tslot) break;                       /* don't cross a slot boundary */
        size_t off=rom_z80_to_offset(rom, ea, tbank);
        if (off==SIZE_MAX || off+2>=rom->size) break;
        if (rom_read_offset(rom,off)!=0xC3) break;
    }
    if (n < JPISLAND_MIN) return 0;
    int seeded=0;
    for (int e=0;e<n;e++){
        size_t off=rom_z80_to_offset(rom, (uint16_t)(tbl+e*3), tbank);
        uint16_t T=(uint16_t)(rom_read_offset(rom,off+1) | (rom_read_offset(rom,off+2)<<8));
        if (T>=0xC000) continue;                          /* RAM target: not code */
        if (in_blacklist(bl,bln,T)) continue;
        int b;
        if (!bankstate_target(bs,T,&b)) continue;         /* defer runtime-unknown bank */
        if (funclist_find(fl,T,b)<0){ funclist_add(fl,T,b,NULL,FUNC_SRC_TABLE,true); seeded++; }
    }
    return seeded;
}

void ff_discover(const SmsRom *rom, FuncList *fl,
                 const uint16_t *blacklist, int blacklist_count){
    /* Iterate to a fixpoint: trace every known entry, harvest CALL targets as
     * new entries, repeat until no new entries appear. */
    int jt_seeded = 0;
    int vec_seeded = 0;
    int isl_seeded = 0;
    g_disp_slot_n = 0;          /* dispatch slots accumulate monotonically below */
    g_pager_n = 0;              /* pager registry accumulates monotonically below */
    bool changed = true;
    int guard = 0;
    while (changed && guard++ < 64){
        changed = false;
        /* Rebuild the table-data registry each pass: as more code is discovered,
         * dense table bounds shrink (stopping at newly-known code), so the marks
         * must be re-derived rather than accreted. The final pass is correct. */
        g_data_iv_n = 0;
        jt_seeded = 0;
        /* snapshot current entry addresses for the "external" set */
        int n = fl->count;
        uint16_t *entries = (uint16_t*)malloc((size_t)(n>0?n:1)*sizeof(uint16_t));

        for (int i=0;i<n;i++){
            if (!fl->items[i].is_entry) continue;
            uint16_t start = fl->items[i].addr;
            int bank = fl->items[i].bank;
            if (in_blacklist(blacklist,blacklist_count,start)) continue;
            TraceResult tr;
            int visible=ff_visible_entries(fl,start,bank,entries,n);
            trace_function(rom, start, bank, entries, visible, &tr);
            detect_pager(&tr, start);   /* register A->slot mapper helpers for call propagation */
            /* Track all three slot banks via the contiguous
             * `ld a,#imm ; ld ($FFFD/$FFFE/$FFFF),a` idiom (linear address-order
             * approximation; the runtime dispatch-miss loop resolves anything we
             * can't see statically). */
            BankState bs; bankstate_init(&bs, start, bank);
            for (int k=0;k<tr.insn_count;k++){
                bankstate_step(&bs, &tr.insns[k], k>0 ? &tr.insns[k-1] : NULL);
                const Z80Insn *in=&tr.insns[k].insn;
                /* computed jp (hl): auto-detect a pointer table and seed targets.
                 * Run this even when the site is ALSO a push-ret computed CALL
                 * (handlers ret to a pushed continuation, e.g. `ld hl,cont ; push
                 * hl ; ld hl,base ; add a,a ; add hl,bc ; ... ; jp (hl)`): the
                 * continuation and the table enumeration are orthogonal, and the
                 * computed-CALL emission is handled independently in code_generator.
                 * ff_seed_jt self-gates to the real table idiom, so a pure computed
                 * call with no table seeds nothing. */
                if (is_computed_jp(in)){
                    int s = ff_seed_jt(rom, fl, &tr, k, &bs, blacklist, blacklist_count);
                    if (s>0){ jt_seeded += s; changed=true; }
                    /* RAM-vector dispatch: if HL came from `ld hl,(slot)`, record
                     * the slot so installs into it (below) seed their handlers. */
                    if (detect_disp_slot(&tr, k)) changed=true;
                }
                /* RAM-vector install: `ld rr,imm ; ld (slot),rr` into a known
                 * dispatch slot installs a handler -> seed the immediate. */
                if ((in->prefix==Z80_PFX_NONE && in->opcode==0x22) ||
                    (in->prefix==Z80_PFX_ED && (in->opcode==0x43||in->opcode==0x53))){
                    int s = seed_vector_install(rom, fl, &tr, k, &bs, blacklist, blacklist_count);
                    if (s>0){ vec_seeded += s; changed=true; }
                }
                /* jp-island table: `ld rr,imm` pointing at a run of jp-absolute
                 * triples -> seed every island's jp-target as an entry. */
                if (in->prefix==Z80_PFX_NONE && in->imm_bits==16 &&
                    (in->opcode==0x21||in->opcode==0x11||in->opcode==0x01)){
                    int s = seed_jp_island(rom, fl, (uint16_t)in->imm, &bs, blacklist, blacklist_count);
                    if (s>0){ isl_seeded += s; changed=true; }
                }
                if (in->cf==Z80_CF_RET || in->cf==Z80_CF_RET_COND){
                    uint16_t rt; int rb;
                    if (trace_ret_jump_target_reg(&tr, tr.insns[k].addr, &rt) && rt < 0xC000 &&
                        !in_blacklist(blacklist,blacklist_count,rt) && bankstate_target(&bs, rt, &rb) &&
                        funclist_find(fl,rt,rb)<0){
                        funclist_add(fl,rt,rb,NULL,FUNC_SRC_JUMP,true);
                        changed=true;
                    }
                    /* its continuation, when the trace does not contain it: the codegen resumes there
                     * by address (`call_by_address(cont)`), so it must be a function. Only a completed
                     * trace has the stack dataflow (Golvellius $2148 -> $2149: nothing else in
                     * func_20FF flows to $2149) */
                    uint16_t rc; bool hc=false;
                    if (trace_ret_jump(&tr, tr.insns[k].addr, &rc, &hc) && hc && rc < 0xC000 &&
                        !insns_have(&tr, rc) &&
                        !in_blacklist(blacklist,blacklist_count,rc) && bankstate_target(&bs, rc, &rb) &&
                        funclist_find(fl,rc,rb)<0){
                        funclist_add(fl,rc,rb,NULL,FUNC_SRC_JUMP,true);
                        changed=true;
                    }
                }
                bool is_call = (in->cf==Z80_CF_CALL || in->cf==Z80_CF_CALL_COND);
                /* only the `visible` entries ff_visible_entries wrote: the rest of the array holds
                 * stale addresses from other functions / uninitialised memory (made the order of
                 * discovery depend on the memory layout: PS AGES En $801F_b32) */
                bool is_tailjump = (in->cf==Z80_CF_JUMP && in->has_target &&
                                    !trace_is_label(&tr,in->target) &&
                                    !is_entry_addr(entries,visible,in->target));
                /* `jp cc,T` across a 16 KB mapper slot is emitted as an external call_by_address
                 * (trace_function never treats it as intra-function), so T must become a function. */
                bool is_condtail = (in->cf==Z80_CF_JUMP_COND && in->has_target &&
                                    ((in->target>>14) != (tr.insns[k].addr>>14)));
                if (is_condtail) is_tailjump = true;
                if (!(is_call || is_tailjump) || !in->has_target) continue;
                uint16_t T=in->target;
                if (in_blacklist(blacklist,blacklist_count,T)) continue;
                int tbank;
                if (!bankstate_target(&bs, T, &tbank)) continue;  /* RAM / defer */
                uint8_t src = is_call ? FUNC_SRC_CALL : FUNC_SRC_JUMP;
                if (funclist_find(fl,T,tbank)<0){
                    funclist_add(fl,T,tbank,NULL,src,true);
                    changed=true;
                }
            }
            trace_free(&tr);
        }
        free(entries);
    }
    if (g_data_iv_n || jt_seeded)
        printf("[SmsRecomp] auto jump-tables: %d table(s), %d target(s) seeded\n",
               g_data_iv_n, jt_seeded);
    if (g_disp_slot_n || vec_seeded)
        printf("[SmsRecomp] RAM dispatch vectors: %d slot(s), %d handler(s) seeded\n",
               g_disp_slot_n, vec_seeded);
    if (isl_seeded)
        printf("[SmsRecomp] jp-island tables: %d target(s) seeded\n", isl_seeded);
}
