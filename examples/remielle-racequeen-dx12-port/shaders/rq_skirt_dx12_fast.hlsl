// RemielleRaceQueen: 36x6=216-Thread Parallel Elastic Ring Skirt Bones Compute Shader (cs_5_0)
// Keeps dispatch(1, 1, 1). Parallelizes the 6 sample points per bone across gtid.y = 0..5,
// compacts active capsule segments + bounding spheres in groupshared memory, and uses a
// 160-bit hit mask for the second soft-normal pass. Mathematically equivalent to rq_skirt_dx12.hlsl.

struct BoneMat {
    float4 r0;
    float4 r1;
    float4 r2;
};

struct NativeBone {
    float4 c0;
    float4 c1;
    float4 c2;
    float4 c3;
};

StructuredBuffer<NativeBone> NativeBones : register(t2);
StructuredBuffer<float4> RigData : register(t1);
RWStructuredBuffer<NativeBone> OutBones : register(u0);

BoneMat LoadBone(uint index) {
    NativeBone native = NativeBones[index];
    BoneMat bone;
    bone.r0 = float4(native.c0.x, native.c1.x, native.c2.x, native.c3.x);
    bone.r1 = float4(native.c0.y, native.c1.y, native.c2.y, native.c3.y);
    bone.r2 = float4(native.c0.z, native.c1.z, native.c2.z, native.c3.z);
    return bone;
}

void StoreBone(uint index, BoneMat bone) {
    NativeBone native = NativeBones[index];
    native.c0.xyz = float3(bone.r0.x, bone.r1.x, bone.r2.x);
    native.c1.xyz = float3(bone.r0.y, bone.r1.y, bone.r2.y);
    native.c2.xyz = float3(bone.r0.z, bone.r1.z, bone.r2.z);
    native.c3.xyz = float3(bone.r0.w, bone.r1.w, bone.r2.w);
    OutBones[index] = native;
}

#define PELVIS_BONE 93u
#define L_THIGH     90u
#define R_THIGH     113u
#define L_LBUTT     96u
#define R_LBUTT     112u
#define MIN_BONES   139u
#define MAX_COPY    256u
#define NR          36u
#define NM          6u
#define NTHREADS    216u
#define NCN         182u
#define NCS         152u
#define ITERS       6u
#define FINAL_PASS  3u
#define SC_N_MAX    2.40f

#define OFF_A0        0u
#define OFF_B0        36u
#define OFF_U0        72u
#define OFF_Q0        108u
#define OFF_N0        144u
#define OFF_LIM       180u
#define OFF_ABI       216u
#define OFF_ABW       252u
#define OFF_BBI       288u
#define OFF_BBW       324u
#define OFF_P0        360u
#define OFF_DP0       576u
#define OFF_ABI_C     792u
#define OFF_ABW_C     828u
#define OFF_CMBT_META 864u
#define OFF_GATE_META 900u
#define OFF_CAP_C0    936u
#define OFF_CAP_BI    1118u
#define OFF_CAP_BW    1300u
#define OFF_CAP_META  1482u
#define OFF_CAP_AB    1664u

static const float SAMPLE_TS[NM] = { 0.16f, 0.33f, 0.50f, 0.68f, 0.85f, 1.00f };

groupshared uint     g_raw_count;
groupshared float3x3 g_PmR;
groupshared float3   g_PmT;
groupshared float3x3 g_PiR;
groupshared float3   g_PiT;
groupshared float    g_gate_L;
groupshared float    g_gate_R;
groupshared float    g_gate_max;
groupshared float4   g_cap_pos[NCN];
groupshared float    g_cap_w[NCN];

// Compacted active capsule segments (contiguous 0..g_active_count-1)
groupshared float4   g_seg_sph[NCS];      // xyz = 0.5*(a+b), w = 0.5*len(ab) + max(ra, rb)
groupshared float4   g_seg_a_ra[NCS];     // xyz = a.xyz, w = a.w
groupshared float4   g_seg_ab_dr[NCS];    // xyz = b.xyz - a.xyz, w = b.w - a.w
groupshared float4   g_seg_abInv_sw[NCS]; // xyz = ab / max(dot(ab, ab), 1e-12), w = sw
groupshared uint     g_active_count;

// Per-bone state
groupshared float3   g_A[NR];
groupshared float3   g_A_sm[NR];
groupshared float3   g_B_cur[NR];
groupshared float3   g_B_next[NR];
groupshared float3   g_B_pol[NR];
groupshared float    g_sc_n[NR];
groupshared float    g_sn_next[NR];
groupshared uint     g_bone_done[NR];

// Per-sample-point reduction scratch for parallel project_bone & step 4
groupshared float4   g_pt_push[NR][NM];   // xyz = push, w = mag

float3x3 invert3x3(float3x3 m) {
    float3 c0 = cross(m[1], m[2]);
    float3 c1 = cross(m[2], m[0]);
    float3 c2 = cross(m[0], m[1]);
    float det = dot(m[0], c0);
    float invD = (abs(det) > 1e-12f) ? (1.0f / det) : 0.0f;
    return transpose(float3x3(c0, c1, c2)) * invD;
}

float3x3 shortest_arc_rot(float3 u0, float3 u1) {
    float3 v = cross(u0, u1);
    float c = clamp(dot(u0, u1), -1.0f, 1.0f);
    float s2 = dot(v, v);
    if (s2 < 1e-12f) return float3x3(1,0,0, 0,1,0, 0,0,1);
    float3x3 vx = float3x3(
         0.0f, -v.z,  v.y,
         v.z,  0.0f, -v.x,
        -v.y,  v.x,  0.0f
    );
    return float3x3(1,0,0, 0,1,0, 0,0,1) + vx + mul(vx, vx) * ((1.0f - c) / s2);
}

float eval_leg_gate(uint thigh_id, uint butt_id, float3x3 PiR) {
    BoneMat tb = LoadBone(thigh_id);
    float3x3 TR = float3x3(tb.r0.xyz, tb.r1.xyz, tb.r2.xyz);
    float3x3 Rloc = mul(PiR, TR);
    float3 d = mul(Rloc, float3(0.0f, 0.0f, -1.0f));
    d /= max(length(d), 1e-8f);
    float ang = degrees(acos(clamp(-d.z, -1.0f, 1.0f)));
    float g_ang = smoothstep(72.00f, 105.00f, ang);

    BoneMat bb = LoadBone(butt_id);
    float3x3 BR = float3x3(bb.r0.xyz, bb.r1.xyz, bb.r2.xyz);
    float3x3 Bloc = mul(PiR, BR);
    float s0 = length(float3(Bloc[0].x, Bloc[1].x, Bloc[2].x));
    float s1 = length(float3(Bloc[0].y, Bloc[1].y, Bloc[2].y));
    float s2 = length(float3(Bloc[0].z, Bloc[1].z, Bloc[2].z));
    float sc = max(s0, max(s1, s2));
    float g_sc = smoothstep(1.180f, 1.280f, sc);
    return max(g_ang, g_sc);
}

float3 eval_pelvis_pt(float3 p0, uint4 bi, float4 bw) {
    float3 pw = float3(0.0f, 0.0f, 0.0f);
    uint idx[4] = { bi.x, bi.y, bi.z, bi.w };
    float w[4]  = { bw.x, bw.y, bw.z, bw.w };
    [unroll]
    for (uint k = 0u; k < 4u; ++k) {
        if (w[k] > 1e-6f) {
            BoneMat bm = LoadBone(idx[k]);
            float3 tp = float3(
                dot(bm.r0.xyz, p0) + bm.r0.w,
                dot(bm.r1.xyz, p0) + bm.r1.w,
                dot(bm.r2.xyz, p0) + bm.r2.w
            );
            pw += w[k] * tp;
        }
    }
    return mul(g_PiR, pw) + g_PiT;
}

void eval_pelvis_cap_gated(uint cn) {
    float4 c0r  = RigData[OFF_CAP_C0 + cn];
    uint4  bi   = (uint4)round(RigData[OFF_CAP_BI + cn]);
    float4 bw   = RigData[OFF_CAP_BW + cn];
    float2 meta = RigData[OFF_CAP_META + cn].xy;
    float  wR   = meta.x;
    float  cOnly = meta.y;
    float  gn   = lerp(g_gate_L, g_gate_R, wR);

    float3x3 MwR = float3x3(0,0,0, 0,0,0, 0,0,0);
    float3   MwT = float3(0.0f, 0.0f, 0.0f);
    uint idx[4] = { bi.x, bi.y, bi.z, bi.w };
    float w[4]  = { bw.x, bw.y, bw.z, bw.w };
    [unroll]
    for (uint k = 0u; k < 4u; ++k) {
        if (w[k] > 1e-6f) {
            BoneMat bm = LoadBone(idx[k]);
            MwR[0] += w[k] * bm.r0.xyz;
            MwR[1] += w[k] * bm.r1.xyz;
            MwR[2] += w[k] * bm.r2.xyz;
            MwT    += w[k] * float3(bm.r0.w, bm.r1.w, bm.r2.w);
        }
    }
    float3 pw = mul(MwR, c0r.xyz) + MwT;
    float3 pl = mul(g_PiR, pw) + g_PiT;
    float3x3 Rloc = mul(g_PiR, MwR);
    float s0 = length(float3(Rloc[0].x, Rloc[1].x, Rloc[2].x));
    float s1 = length(float3(Rloc[0].y, Rloc[1].y, Rloc[2].y));
    float s2 = length(float3(Rloc[0].z, Rloc[1].z, Rloc[2].z));
    float sc_max = clamp(max(s0, max(s1, s2)), 0.96f, 1.45f);
    float sc_eff = (cOnly > 0.5f) ? sc_max : lerp(1.0f, sc_max, gn);
    g_cap_pos[cn] = float4(pl, c0r.w * sc_eff);
    g_cap_w[cn]   = (cOnly > 0.5f) ? gn : 1.0f;
}

float3 push_pt_caps(float3 pt, float margin, float3 n_hint, float thr, float tgt, bool use_soft) {
    float best_pen = 0.0f;
    float3 best_diff = float3(0.0f, 0.0f, 0.0f);
    float best_dist = 1.0f;
    uint active_n = g_active_count;

    // 160-bit mask of capsules that actually penetrated (> 1e-6f) for soft-normal pass 2
    uint hit_mask0 = 0u;
    uint hit_mask1 = 0u;
    uint hit_mask2 = 0u;
    uint hit_mask3 = 0u;
    uint hit_mask4 = 0u;

    [loop]
    for (uint s = 0u; s < active_n; ++s) {
        float4 sph = g_seg_sph[s];
        float3 dm = pt - sph.xyz;
        float br = sph.w + margin;
        if (dot(dm, dm) >= br * br) continue;

        float4 a_ra = g_seg_a_ra[s];
        float4 ab_dr = g_seg_ab_dr[s];
        float4 abInv_sw = g_seg_abInv_sw[s];
        float3 pa = pt - a_ra.xyz;
        float t = saturate(dot(pa, abInv_sw.xyz));
        float3 diff = pa - t * ab_dr.xyz;
        float rad = a_ra.w + t * ab_dr.w + margin;
        float dist2 = dot(diff, diff);
        if (rad > 0.0f && dist2 < rad * rad) {
            float dist = sqrt(dist2);
            float pen = (rad - dist) * abInv_sw.w;
            if (pen > 1e-6f) {
                if (use_soft) {
                    uint word = s >> 5u;
                    uint bit = 1u << (s & 31u);
                    if (word == 0u) hit_mask0 |= bit;
                    else if (word == 1u) hit_mask1 |= bit;
                    else if (word == 2u) hit_mask2 |= bit;
                    else if (word == 3u) hit_mask3 |= bit;
                    else hit_mask4 |= bit;
                }
                if (pen > best_pen) {
                    best_pen = pen;
                    best_diff = diff;
                    best_dist = dist;
                }
            }
        }
    }
    if (best_pen <= 1e-6f) return float3(0.0f, 0.0f, 0.0f);
    if (!use_soft) {
        float3 n = (best_dist > 1e-6f) ? (best_diff / best_dist) : n_hint;
        float dh = dot(n, n_hint);
        if (dh < thr) {
            n = n - (dh - tgt) * n_hint;
            n /= max(length(n), 1e-9f);
        }
        return n * best_pen;
    }

    float band = 0.0020f;
    float min_pen = max(1e-6f, best_pen - band);
    float3 n_acc = float3(0.0f, 0.0f, 0.0f);
    uint masks[5] = { hit_mask0, hit_mask1, hit_mask2, hit_mask3, hit_mask4 };

    [unroll]
    for (uint w = 0u; w < 5u; ++w) {
        uint m = masks[w];
        [loop]
        while (m != 0u) {
            uint b = firstbitlow(m);
            m &= (m - 1u);
            uint s2 = (w << 5u) | b;
            float4 a_ra = g_seg_a_ra[s2];
            float4 ab_dr = g_seg_ab_dr[s2];
            float4 abInv_sw = g_seg_abInv_sw[s2];
            float3 pa = pt - a_ra.xyz;
            float t = saturate(dot(pa, abInv_sw.xyz));
            float3 diff = pa - t * ab_dr.xyz;
            float rad = a_ra.w + t * ab_dr.w + margin;
            float dist = length(diff);
            float pen = (rad - dist) * abInv_sw.w;
            if (pen > min_pen) {
                float ww = (pen - (best_pen - band)) / band;
                ww = ww * ww;
                float3 ni = (dist > 1e-6f) ? (diff / dist) : n_hint;
                float dh = dot(ni, n_hint);
                if (dh < tgt) {
                    ni = ni + (tgt - dh) * n_hint;
                    ni /= max(length(ni), 1e-9f);
                }
                n_acc += ww * ni;
            }
        }
    }
    float nl = length(n_acc);
    float3 n_out = (nl > 1e-8f) ? (n_acc / nl) : n_hint;
    return n_out * best_pen;
}

float3x3 build_ring_M3(
    uint i, float gi, float sc_n,
    float4 a0l, float4 b0e, float4 u0a, float4 q0b, float4 n0i, float4 lim,
    float sc_hi_c, float ex_hi_c,
    out float3 n1_out)
{
    uint ip = (i + 1u == NR) ? 0u : (i + 1u);
    uint im = (i == 0u) ? (NR - 1u) : (i - 1u);

    float3 v1 = g_B_cur[i] - g_A[i];
    float ln = max(length(v1), 1e-8f);
    float3 u1 = v1 / ln;
    float sc_hi_eff = lerp(lim.w, sc_hi_c, gi);
    float ex_hi_eff = lerp(lim.y, ex_hi_c, gi);
    float sc_z = clamp(ln / a0l.w, lim.z, sc_hi_eff);

    float3 tx = g_B_cur[ip] - g_B_cur[im];
    float tx_len = max(length(tx), 1e-8f);
    float tx_tgt = clamp(tx_len, lim.x * b0e.w, ex_hi_eff * b0e.w);
    float3 ex1 = tx * (tx_tgt / tx_len);

    float3x3 R = shortest_arc_rot(u0a.xyz, u1);
    float3 n1 = mul(R, n0i.xyz);
    float3 q_r = mul(R, q0b.xyz);
    n1_out = n1;

    float3 ex1_safe = dot(ex1, q_r) * q_r + dot(ex1, u1) * u1;
    float3 mq0 = (ex1_safe - q0b.w * sc_z * u1) / max(u0a.w, 1e-8f);

    float3x3 E1 = float3x3(
        mq0.x, sc_n * n1.x, sc_z * u1.x,
        mq0.y, sc_n * n1.y, sc_z * u1.y,
        mq0.z, sc_n * n1.z, sc_z * u1.z
    );
    float3x3 E0T = float3x3(
        q0b.xyz,
        n0i.xyz,
        u0a.xyz
    );
    return mul(E1, E0T);
}

void clamp_hem_bone(
    uint i, float gi, float is_front_f,
    float l0, float3 q0, float3 n0, float4 lim, float sc_hi_c)
{
    float3 v2 = g_B_cur[i] - g_A[i];
    float z_cap_coef = lerp(0.16f, (is_front_f > 0.5f) ? 0.16f : 0.22f, gi);
    float z_kick     = lerp(0.65f, (is_front_f > 0.5f) ? 0.00f : 0.50f, gi);
    float z_cap = z_cap_coef * l0;
    if (v2.z > z_cap) {
        float ex = v2.z - z_cap;
        v2.z = z_cap;
        if (z_kick > 1e-6f) v2 += (ex * z_kick) * n0;
    }
    if (is_front_f > 0.5f && gi > 1e-5f) {
        float out_n = dot(v2, n0);
        float max_out = 0.58f * l0;
        if (out_n > max_out) v2 -= (gi * (out_n - max_out)) * n0;
        float lat_q = dot(v2, q0);
        float max_lat = 0.22f * l0;
        if (abs(lat_q) > max_lat) v2 -= (gi * (lat_q - sign(lat_q) * max_lat)) * q0;
    }
    float sc_hi_eff = lerp(lim.w, sc_hi_c, gi);
    float ln2 = max(length(v2), 1e-8f);
    g_B_cur[i] = g_A[i] + v2 * (clamp(ln2, l0 * lim.z, l0 * sc_hi_eff) / ln2);
}

void project_bone_parallel(
    uint i, uint k, uint sub_iters, float gi, float is_front_f,
    float l0, float3 u0, float3 q0, float3 n0, float4 lim, float sc_hi_c,
    float4 dpm)
{
    float t_floor = lerp(0.28f, (is_front_f > 0.5f) ? 0.65f : 0.32f, gi);
    float nh_w    = lerp(0.65f, 0.55f, gi);
    float thr     = lerp(-0.15f, (is_front_f > 0.5f) ? -0.10f : 0.15f, gi);
    float tgt     = lerp( 0.35f, (is_front_f > 0.5f) ?  0.25f : 0.45f, gi);
    bool use_soft = (gi > 1e-5f);
    float3 ai = g_A[i];

    if (k == 0u) g_bone_done[i] = 0u;
    GroupMemoryBarrierWithGroupSync();

    [loop]
    for (uint sub = 0u; sub < sub_iters; ++sub) {
        if (g_bone_done[i] == 0u) {
            float3 v = g_B_cur[i] - ai;
            float ln = max(length(v), 1e-8f);
            float3x3 R = shortest_arc_rot(u0, v / ln);
            float3 n1 = mul(R, n0);
            float3 nh = nh_w * n1 + (1.0f - nh_w) * n0;
            nh /= max(length(nh), 1e-8f);
            float sc = ln / l0;

            float3 pt = ai + mul(R, dpm.xyz * sc);
            float3 push = push_pt_caps(pt, dpm.w, nh, thr, tgt, use_soft);
            g_pt_push[i][k] = float4(push, length(push));
        }
        GroupMemoryBarrierWithGroupSync();

        if (k == 0u && g_bone_done[i] == 0u) {
            float max_mag = 0.0f;
            float best_eff_mag = 0.0f;
            float3 best_eff = float3(0.0f, 0.0f, 0.0f);
            float3 acc_eff = float3(0.0f, 0.0f, 0.0f);
            float  acc_w   = 0.0f;
            [unroll]
            for (uint m = 0u; m < NM; ++m) {
                float4 pm = g_pt_push[i][m];
                if (pm.w > max_mag) max_mag = pm.w;
                float3 eff = pm.xyz / max(SAMPLE_TS[m], t_floor);
                float em = length(eff);
                if (em > best_eff_mag) { best_eff_mag = em; best_eff = eff; }
                if (use_soft) {
                    float wk = em * em;
                    acc_eff += wk * eff;
                    acc_w   += wk;
                }
            }
            if (max_mag < 1e-6f) {
                g_bone_done[i] = 1u;
            } else {
                if (use_soft) {
                    float3 step_v = acc_eff / max(acc_w, 1e-12f);
                    float sn = length(step_v);
                    if (sn > 1e-8f) step_v *= (best_eff_mag / max(sn, 0.5f * best_eff_mag));
                    g_B_cur[i] += step_v;
                } else {
                    g_B_cur[i] += best_eff;
                }
                clamp_hem_bone(i, gi, is_front_f, l0, q0, n0, lim, sc_hi_c);
            }
        }
        GroupMemoryBarrierWithGroupSync();
    }
}

[numthreads(36, 6, 1)]
void main(uint3 gtid : SV_GroupThreadID, uint gidx : SV_GroupIndex) {
    uint i = gtid.x;
    uint k = gtid.y;
    uint ip = (i + 1u == NR) ? 0u : (i + 1u);
    uint im = (i == 0u) ? (NR - 1u) : (i - 1u);

    if (gidx == 0u) {
        uint raw_count = 0u, raw_stride = 0u;
        NativeBones.GetDimensions(raw_count, raw_stride);
        g_raw_count = raw_count;
        if (raw_count >= MIN_BONES) {
            BoneMat pm = LoadBone(PELVIS_BONE);
            float3x3 PmR = float3x3(pm.r0.xyz, pm.r1.xyz, pm.r2.xyz);
            float3 PmT = float3(pm.r0.w, pm.r1.w, pm.r2.w);
            float3x3 PiR = invert3x3(PmR);
            g_PmR = PmR;
            g_PmT = PmT;
            g_PiR = PiR;
            g_PiT = -mul(PiR, PmT);
            float gl = eval_leg_gate(L_THIGH, L_LBUTT, PiR);
            float gr = eval_leg_gate(R_THIGH, R_LBUTT, PiR);
            g_gate_L = gl;
            g_gate_R = gr;
            g_gate_max = max(gl, gr);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    uint raw_count = g_raw_count;
    uint n_copy = min(raw_count, MAX_COPY);
    [loop]
    for (uint c_i = gidx; c_i < n_copy; c_i += NTHREADS) {
        OutBones[c_i] = NativeBones[c_i];
    }
    if (raw_count < MIN_BONES) {
        if (k == 0u) {
            uint fb_idx = (raw_count > PELVIS_BONE) ? PELVIS_BONE : 0u;
            BoneMat fb = LoadBone(fb_idx);
            uint bid = (uint)round(RigData[OFF_N0 + i].w);
            if (bid < raw_count) StoreBone(bid, fb);
        }
        return;
    }
    GroupMemoryBarrierWithGroupSync();

    // All 182 capsules evaluated in a single wave across 216 threads!
    if (gidx < NCN) {
        eval_pelvis_cap_gated(gidx);
    }

    // Load per-bone rig data into registers (shared across all k=0..5 for bone i)
    float4 a0l = RigData[OFF_A0 + i];
    float4 b0e = RigData[OFF_B0 + i];
    float4 u0a = RigData[OFF_U0 + i];
    float4 q0b = RigData[OFF_Q0 + i];
    float4 n0i = RigData[OFF_N0 + i];
    float4 lim = RigData[OFF_LIM + i];
    float4 cmeta = RigData[OFF_CMBT_META + i];
    float4 gmeta = RigData[OFF_GATE_META + i];
    float3 u0 = u0a.xyz;
    float3 q0 = q0b.xyz;
    float3 n0 = n0i.xyz;
    float  l0 = a0l.w;
    float  bw         = cmeta.x;
    float  is_back_f  = cmeta.y;
    float  is_front_f = cmeta.z;
    float  sc_hi_c    = cmeta.w;
    float  ex_hi_c    = gmeta.x;
    float  gi = max(lerp(g_gate_L, g_gate_R, gmeta.y), gmeta.z * g_gate_max);
    float  gb = gi * is_back_f;
    float4 dpm_k = RigData[OFF_DP0 + i * NM + k];

    float3 B_skin = float3(0.0f, 0.0f, 0.0f);
    if (k == 0u) {
        float3 A_17 = eval_pelvis_pt(a0l.xyz, (uint4)round(RigData[OFF_ABI + i]), RigData[OFF_ABW + i]);
        if (gb > 1e-5f) {
            float3 A_cmbt = eval_pelvis_pt(a0l.xyz, (uint4)round(RigData[OFF_ABI_C + i]), RigData[OFF_ABW_C + i]);
            g_A[i] = lerp(A_17, A_cmbt, gb);
        } else {
            g_A[i] = A_17;
        }
        B_skin = eval_pelvis_pt(b0e.xyz, (uint4)round(RigData[OFF_BBI + i]), RigData[OFF_BBW + i]);
        g_sc_n[i] = 1.0f;
    }
    GroupMemoryBarrierWithGroupSync();

    // Compact active capsule segments contiguously into g_seg_*[0..g_active_count-1]
    if (gidx == 0u) {
        uint cnt = 0u;
        [loop]
        for (uint s = 0u; s < NCS; ++s) {
            float2 ab_f = RigData[OFF_CAP_AB + s].xy;
            uint ia = (uint)round(ab_f.x);
            uint ib = (uint)round(ab_f.y);
            float sw = min(g_cap_w[ia], g_cap_w[ib]);
            if (sw <= 1e-5f) continue;
            float4 a = g_cap_pos[ia];
            float4 b = g_cap_pos[ib];
            float3 ab = b.xyz - a.xyz;
            float ab2 = max(dot(ab, ab), 1e-12f);
            float3 mid = 0.5f * (a.xyz + b.xyz);
            float bound_r = 0.5f * sqrt(ab2) + max(a.w, b.w);
            g_seg_sph[cnt] = float4(mid, bound_r);
            g_seg_a_ra[cnt] = a;
            g_seg_ab_dr[cnt] = float4(ab, b.w - a.w);
            g_seg_abInv_sw[cnt] = float4(ab / ab2, sw);
            cnt++;
        }
        g_active_count = cnt;
    }
    GroupMemoryBarrierWithGroupSync();

    // Gated back waist outward guard (skipped entirely in street!)
    if (g_gate_max > 1e-5f) {
        if (k == 0u && gb > 1e-5f && bw > 0.01f) {
            float m_w = dpm_k.w + 0.0010f;
            [loop]
            for (uint ws = 0u; ws < 4u; ++ws) {
                float3 pa = push_pt_caps(g_A[i], m_w, n0, 0.15f, 0.45f, true);
                float oa = dot(pa, n0);
                if (oa > 1e-6f) g_A[i] += (gb * oa) * n0;
            }
        }
        GroupMemoryBarrierWithGroupSync();
        if (k == 0u) {
            if (gb > 1e-5f && bw > 0.01f) {
                float3 avg_a = 0.5f * (g_A[im] + g_A[ip]);
                float oa = dot(avg_a - g_A[i], n0);
                g_A_sm[i] = (oa > 0.0f) ? (g_A[i] + (0.55f * bw * gb) * oa * n0) : g_A[i];
            } else {
                g_A_sm[i] = g_A[i];
            }
        }
        GroupMemoryBarrierWithGroupSync();
        if (k == 0u) g_A[i] = g_A_sm[i];
        GroupMemoryBarrierWithGroupSync();
    }

    // Step 0: Gated back anti-suction drape init
    if (k == 0u) {
        float3 B_init = B_skin;
        if (gb > 1e-5f && bw > 0.01f) {
            float3 B_rest_hang = g_A[i] + (b0e.xyz - a0l.xyz);
            float inward = dot(B_rest_hang - B_skin, n0);
            if (inward > 0.018f) {
                B_init = B_skin + (inward - 0.018f) * (0.95f * bw * gb) * n0;
            }
        }
        g_B_cur[i] = B_init;
    }
    GroupMemoryBarrierWithGroupSync();

    // Step 1: Initial gentle outward ring smooth ONLY on bridge zones
    [loop]
    for (uint it1 = 0u; it1 < 2u; ++it1) {
        if (k == 0u) {
            if (bw <= 1e-5f) {
                g_B_next[i] = g_B_cur[i];
            } else {
                float3 avg = 0.5f * (g_B_cur[im] + g_B_cur[ip]);
                float alpha = ((dot(avg - g_B_cur[i], n0) > 0.0f) ? 0.65f : 0.25f) * bw;
                g_B_next[i] = g_B_cur[i] + alpha * (avg - g_B_cur[i]);
            }
        }
        GroupMemoryBarrierWithGroupSync();
        if (k == 0u) g_B_cur[i] = g_B_next[i];
        GroupMemoryBarrierWithGroupSync();
    }
    if (k == 0u) clamp_hem_bone(i, gi, is_front_f, l0, q0, n0, lim, sc_hi_c);
    GroupMemoryBarrierWithGroupSync();

    // Step 2: Alternating 360-deg capsule push-out + bridge_w-gated outward smooth
    [loop]
    for (uint it = 0u; it <= ITERS; ++it) {
        project_bone_parallel(i, k, 6u, gi, is_front_f, l0, u0, q0, n0, lim, sc_hi_c, dpm_k);
        if (it == ITERS) break;

        if (k == 0u) {
            float3 avg = 0.5f * (g_B_cur[im] + g_B_cur[ip]);
            float3 v = g_B_cur[i] - g_A[i];
            float3 n1 = mul(shortest_arc_rot(u0, v / max(length(v), 1e-8f)), n0);
            float3 delta = avg - g_B_cur[i];
            float oc = dot(delta, n1);
            float3 tc = delta - oc * n1;
            float t_lam = 0.12f + 0.43f * bw;
            g_B_next[i] = g_B_cur[i] + t_lam * tc + (((oc > 0.0f) ? 0.85f : 0.15f) * bw) * oc * n1;
        }
        GroupMemoryBarrierWithGroupSync();

        if (k == 0u) {
            g_B_cur[i] = g_B_next[i];
            clamp_hem_bone(i, gi, is_front_f, l0, q0, n0, lim, sc_hi_c);
        }
        GroupMemoryBarrierWithGroupSync();
    }

    // Step 3: Final outward-only polish (3 passes)
    [loop]
    for (uint p3 = 0u; p3 < FINAL_PASS; ++p3) {
        if (k == 0u) {
            float3 avg = 0.5f * (g_B_cur[im] + g_B_cur[ip]);
            float3 v = g_B_cur[i] - g_A[i];
            float3 n1 = mul(shortest_arc_rot(u0, v / max(length(v), 1e-8f)), n0);
            float3 delta = avg - g_B_cur[i];
            float oc = dot(delta, n1);
            float3 tc = delta - oc * n1;
            g_B_next[i] = (oc > 0.0f)
                ? (g_B_cur[i] + (0.10f + 0.35f * bw) * tc + (0.75f * bw) * oc * n1)
                : (g_B_cur[i] + (0.10f + 0.25f * bw) * tc);
        }
        GroupMemoryBarrierWithGroupSync();
        if (k == 0u) g_B_cur[i] = g_B_next[i];
        GroupMemoryBarrierWithGroupSync();
    }

    // Gated post-polish collision projection (zero effect in street!)
    if (g_gate_max > 1e-5f) {
        if (k == 0u) {
            g_B_pol[i] = g_B_cur[i];
            if (gi > 1e-5f) clamp_hem_bone(i, gi, is_front_f, l0, q0, n0, lim, sc_hi_c);
        }
        GroupMemoryBarrierWithGroupSync();
        project_bone_parallel(i, k, 6u, gi, is_front_f, l0, u0, q0, n0, lim, sc_hi_c, dpm_k);
        if (k == 0u) g_B_cur[i] = lerp(g_B_pol[i], g_B_cur[i], gi);
        GroupMemoryBarrierWithGroupSync();
    }

    // Step 4: Adaptive mid-arch sc_n (parallel across k = 0..4!)
    {
        float3 n1;
        float3x3 M3_0 = build_ring_M3(i, gi, 1.0f, a0l, b0e, u0a, q0b, n0i, lim, sc_hi_c, ex_hi_c, n1);
        float3 t0 = g_A[i] - mul(M3_0, a0l.xyz);
        if (k < 5u) {
            float4 p0dn = RigData[OFF_P0 + i * NM + k];
            float margin = dpm_k.w;
            float3 pt = mul(M3_0, p0dn.xyz) + t0;
            float3 push = push_pt_caps(pt, margin, n1, -0.15f, 0.35f, false);
            float on = dot(push, n1);
            float need_k = (on > 1e-6f && p0dn.w > 0.003f) ? (1.0f + on / p0dn.w) : 1.0f;
            g_pt_push[i][k].x = need_k;
        }
        GroupMemoryBarrierWithGroupSync();
        if (k == 0u) {
            float need = 1.0f;
            [unroll]
            for (uint m = 0u; m < 5u; ++m) {
                need = max(need, g_pt_push[i][m].x);
            }
            g_sc_n[i] = clamp(need, 1.0f, SC_N_MAX);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    [loop]
    for (uint p4 = 0u; p4 < 2u; ++p4) {
        if (k == 0u) {
            float avg_sn = 0.5f * (g_sc_n[im] + g_sc_n[ip]);
            float sn_br = (p4 == 0u) ? max(g_sc_n[i], avg_sn) : (0.5f * g_sc_n[i] + 0.5f * avg_sn);
            float sn_sd = 0.75f * g_sc_n[i] + 0.25f * avg_sn;
            g_sn_next[i] = lerp(sn_sd, sn_br, bw);
        }
        GroupMemoryBarrierWithGroupSync();
        if (k == 0u) g_sc_n[i] = g_sn_next[i];
        GroupMemoryBarrierWithGroupSync();
    }

    // Final bone matrix write
    if (k == 0u) {
        float sc_n_eff = lerp(g_sc_n[i], 1.0f, gi);
        float3 n1_fin;
        float3x3 M3 = build_ring_M3(i, gi, sc_n_eff, a0l, b0e, u0a, q0b, n0i, lim, sc_hi_c, ex_hi_c, n1_fin);
        float3 t_loc = g_A[i] - mul(M3, a0l.xyz);
        float3x3 M3w = mul(g_PmR, M3);
        float3 tw = mul(g_PmR, t_loc) + g_PmT;

        BoneMat outB;
        outB.r0 = float4(M3w[0], tw.x);
        outB.r1 = float4(M3w[1], tw.y);
        outB.r2 = float4(M3w[2], tw.z);
        uint bid = (uint)round(n0i.w);
        if (bid < raw_count) StoreBone(bid, outB);
    }
}
