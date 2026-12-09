// Cartridge Fixer: bit voting. A worn chip that never gives a sector right
// still gives most of its bits right, and other bits each time: the value each
// bit takes most often over many wrong reads, checked against a hash, can be
// the right sector. Where the vote is close, the doubtful bits are tried both ways.

#include "fixer_int.h"

#define VOTE_BITS       (FIX_SECTOR * 8)
#define VOTE_MAX_READS  0xFFFFu
#define VOTE_RARE_SHARE 16          // doubtful: the rarer value came at least once in this many reads

struct FixVote {
    u32 n;                          // reads counted
    bool shut;                      // no more reads counted, no more votes
    u16 ones[VOTE_BITS];            // per bit: reads that gave 1
};

FixVote* FixVote_New(void) {
    return (FixVote*) calloc(1, sizeof(FixVote));
}

u32 FixVote_Reads(const FixVote* v) {
    return v ? v->n : 0;
}

bool FixVote_Open(const FixVote* v) {
    return v && !v->shut;
}

void FixVote_Shut(FixVote* v) {
    if (v) v->shut = true;
}

void FixVote_Add(FixVote* v, const u8* data) {
    if (v->shut || (v->n >= VOTE_MAX_READS)) return;
    v->n++;
    u16* o = v->ones;
    for (u32 i = 0; i < FIX_SECTOR; i++, o += 8) {
        u32 b = data[i];
        if (!b) continue;
        o[0] += b & 1; o[1] += (b >> 1) & 1; o[2] += (b >> 2) & 1; o[3] += (b >> 3) & 1;
        o[4] += (b >> 4) & 1; o[5] += (b >> 5) & 1; o[6] += (b >> 6) & 1; o[7] += b >> 7;
    }
}

static void fv_majority(const FixVote* v, u8* out) {
    const u16* o = v->ones;
    for (u32 i = 0; i < FIX_SECTOR; i++, o += 8) {
        u32 b = 0;
        for (u32 k = 0; k < 8; k++)
            if (2u * o[k] > v->n) b |= 1u << k;
        out[i] = (u8) b;
    }
}

static inline u32 fv_rare(const FixVote* v, u32 i) {
    return min((u32) v->ones[i], v->n - v->ones[i]);
}

static inline bool fv_doubt(const FixVote* v, u32 i) {
    return v->n && (fv_rare(v, i) * VOTE_RARE_SHARE >= v->n);
}

u32 FixVote_Doubtful(const FixVote* v) {
    u32 n = 0;
    for (u32 i = 0; v && (i < VOTE_BITS); i++) n += fv_doubt(v, i);
    return n;
}

// The `max` most doubtful bits of the sectors with open votes (the rarer value
// most often, in share of that sector's reads), most doubtful first. Bit index:
// sector * VOTE_BITS + bit.
static u32 fv_pick(FixVote* const* votes, u32 nsec, u32* idx, u32 max) {
    u32 rare[FIX_VOTE_MAX_DOUBT], reads[FIX_VOTE_MAX_DOUBT], n = 0;
    for (u32 s = 0; (s < nsec) && max; s++) {
        const FixVote* v = votes[s];
        if (!v || v->shut || !v->n) continue;
        for (u32 i = 0; i < VOTE_BITS; i++) {
            if (!fv_doubt(v, i)) continue;
            u32 r = fv_rare(v, i);
            // r / v->n against the last kept share, without division
            if ((n == max) && ((u64) r * reads[n - 1] <= (u64) rare[n - 1] * v->n)) continue;
            u32 j = (n < max) ? n++ : n - 1;
            for (; (j > 0) && ((u64) rare[j - 1] * v->n < (u64) r * reads[j - 1]); j--) {
                rare[j] = rare[j - 1];
                reads[j] = reads[j - 1];
                idx[j] = idx[j - 1];
            }
            rare[j] = r;
            reads[j] = v->n;
            idx[j] = (s * VOTE_BITS) + i;
        }
    }
    return n;
}

// The majority of every sector with an open vote (the others keep what `out` holds),
// then each combination of the most doubtful bits flipped (at most 2^max_doubt - 1
// more), in Gray code order: one flip per candidate. On a hit `out` holds it.
bool FixVote_Solve(FixVote* const* votes, u32 nsec, u32 max_doubt, FixVoteCheck check, void* ctx,
                   u8* out, u32* tried) {
    u32 idx[FIX_VOTE_MAX_DOUBT];
    for (u32 s = 0; s < nsec; s++)
        if (FixVote_Open(votes[s]) && votes[s]->n) fv_majority(votes[s], out + (s * FIX_SECTOR));
    (*tried)++;
    if (check(ctx, out)) return true;
    u32 k = fv_pick(votes, nsec, idx, min(max_doubt, (u32) FIX_VOTE_MAX_DOUBT));
    for (u32 c = 1; c < (1u << k); c++) {
        u32 bit = idx[__builtin_ctz(c)];
        out[bit >> 3] ^= (u8) (1u << (bit & 7));
        (*tried)++;
        if (check(ctx, out)) return true;
    }
    return false;
}
