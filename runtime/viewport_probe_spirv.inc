/* Shadow viewport clip-space remap. Rewrites gl_Position only at vertex-entry returns.
 * Keep modules with push constants, nonzero stream routing, or unsupported
 * position layouts unchanged. */
static uint32_t *vp_probe_spirv(const uint32_t *s, uint64_t n, uint64_t *outn) {
    if (n < 10 || n > 10000000 || s[0] != 0x07230203) return NULL;
    uint32_t ep = 0, pos = 0, pos_struct = 0, member = 0, var = 0, out_vec = 0, out_ptr = 0;
    uint32_t f32 = 0, vec4 = 0, u32 = 0, returns = 0, fun = 0;
    uint64_t types_at = 0;
    for (uint64_t q = 5; q < n;) {
        uint32_t wc = s[q] >> 16, op = s[q] & 65535;
        if (!wc || q + wc > n) return NULL;
        const uint32_t *a = s + q + 1;
        switch (op) {
        case 15: if (wc >= 4) { if (ep || a[0] != 0) return NULL; ep = a[1]; } break;
        case 22: if (wc == 3 && a[1] == 32) f32 = a[0]; break;
        case 21: if (wc == 4 && a[1] == 32 && !a[2]) u32 = a[0]; break;
        case 23: if (wc == 4 && a[1] == f32 && a[2] == 4) vec4 = a[0]; break;
        case 71:
            if (wc >= 4 && a[1] == 11) {
                if (a[2] == 9 || a[2] == 10 || a[2] == 5253) return NULL;
                if (a[2] == 0) pos = a[0];
            }
            break;
        case 72:
            if (wc >= 5 && a[2] == 11) {
                if (a[3] == 9 || a[3] == 10 || a[3] == 5253) return NULL;
                if (a[3] == 0) pos_struct = a[0], member = a[1];
            }
            break;
        case 59: if (wc >= 4 && a[2] == 9) return NULL; break;
        case 54: if (wc == 5) fun = a[1]; break;
        case 56: fun = 0; break;
        case 253: if (ep && fun == ep) returns++; break;
        }
        if (!types_at && op >= 19 && op <= 39) types_at = q;
        q += wc;
    }
    if (!ep || !returns || !types_at || !f32 || !vec4 || (!pos && !pos_struct) || (pos && pos_struct)) return NULL;
    uint32_t struct_ptr = 0;
    for (uint64_t q = types_at; q < n;) {
        uint32_t wc = s[q] >> 16, op = s[q] & 65535;
        const uint32_t *a = s + q + 1;
        if (op == 30 && a[0] == pos_struct && wc > 2 + member) out_vec = a[1 + member];
        if (op == 32 && wc == 4 && a[1] == 3) {
            if (a[2] == vec4) out_ptr = a[0];
            if (a[2] == pos_struct) struct_ptr = a[0];
        }
        if (op == 59 && wc >= 4 && a[2] == 3) {
            if (struct_ptr && a[0] == struct_ptr) { if (var) return NULL; var = a[1]; }
            if (a[1] == pos) { if (a[0] != out_ptr) return NULL; out_vec = vec4; }
        }
        if (op == 54) break;
        q += wc;
    }
    if (out_vec != vec4 || (!pos && !var)) return NULL;
    uint32_t *r = malloc((n + 140 + (uint64_t)returns * 120) * 4);
    if (!r) return NULL;
    memcpy(r, s, 20);
    uint64_t k = 5;
    uint32_t next = s[3];
    uint32_t block = next++, pblock = next++, pvec = next++, pc = next++, zero = next++;
    uint32_t index = member ? next++ : zero;
    int new_u32 = !u32, new_out_ptr = !out_ptr && !pos;
    if (new_u32) u32 = next++;
    if (new_out_ptr) out_ptr = next++;
    int globals = 0;
    fun = 0;
#define VP_EMIT(OP, ...) do { const uint32_t a_[] = {__VA_ARGS__}; uint32_t wc_ = 1u + (uint32_t)(sizeof a_ / 4); r[k++] = (wc_ << 16) | (OP); memcpy(r+k,a_,sizeof a_); k += wc_-1; } while (0)
    for (uint64_t q = 5; q < n;) {
        uint32_t wc = s[q] >> 16, op = s[q] & 65535;
        if (q == types_at) {
            VP_EMIT(71, block, 2);                /* Block */
            VP_EMIT(72, block, 0, 35, 0);         /* Offset 0 */
        }
        if (op == 54) {
            fun = s[q+2];
            if (!globals) {
                if (new_u32) { VP_EMIT(21, u32, 32, 0); }
                if (new_out_ptr) { VP_EMIT(32, out_ptr, 3, vec4); }
                VP_EMIT(30, block, vec4);
                VP_EMIT(32, pblock, 9, block);
                VP_EMIT(32, pvec, 9, vec4);
                VP_EMIT(43, u32, zero, 0);
                if (member) { VP_EMIT(43, u32, index, member); }
                VP_EMIT(59, pblock, pc, 9);
                globals = 1;
            }
        }
        if (op == 56) fun = 0;
        if (op == 253 && fun == ep) {
            uint32_t ptr = pos;
            if (!ptr) { ptr = next++; VP_EMIT(65, out_ptr, ptr, var, index); }
            uint32_t vp = next++, c = next++, v = next++, x = next++, y = next++, w = next++;
            uint32_t sx = next++, sy = next++, tx = next++, ty = next++, xa = next++, ya = next++;
            uint32_t xb = next++, yb = next++, xx = next++, yy = next++, t = next++, u = next++;
            VP_EMIT(65, pvec, vp, pc, zero);
            VP_EMIT(61, vec4, c, vp);
            VP_EMIT(61, vec4, v, ptr);
            VP_EMIT(81, f32, x, v, 0); VP_EMIT(81, f32, y, v, 1); VP_EMIT(81, f32, w, v, 3);
            VP_EMIT(81, f32, sx, c, 0); VP_EMIT(81, f32, sy, c, 1);
            VP_EMIT(81, f32, tx, c, 2); VP_EMIT(81, f32, ty, c, 3);
            VP_EMIT(133, f32, xa, x, sx); VP_EMIT(133, f32, ya, y, sy);
            VP_EMIT(133, f32, xb, w, tx); VP_EMIT(133, f32, yb, w, ty);
            VP_EMIT(129, f32, xx, xa, xb); VP_EMIT(129, f32, yy, ya, yb);
            VP_EMIT(82, vec4, t, xx, v, 0); VP_EMIT(82, vec4, u, yy, t, 1);
            VP_EMIT(62, ptr, u);
        }
        if (op == 15 && s[1] >= 0x00010400) {
            r[k++] = ((wc+1) << 16) | op;
            memcpy(r+k,s+q+1,(wc-1)*4);k += wc-1;
            r[k++] = pc;
        } else {
            memcpy(r+k,s+q,wc*4);k += wc;
        }
        q += wc;
    }
#undef VP_EMIT
    r[3] = next; *outn = k;
    return r;
}
