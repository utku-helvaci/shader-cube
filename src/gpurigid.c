// SPDX-License-Identifier: MIT
/*
 * Compute-shader rigid boxes (see gpurigid.h).  Per substep:
 *
 *   blast      (when asked) kick and spin every box
 *   integrate  v += g dt; predicted pose from v, w        (state -> A)
 *   clear      empty the grid
 *   insert     each box into its grid cell (atomics)      (A -> grid)
 *   solve x2   Jacobi: each box's contacts correct its     (A -> B -> A)
 *              position and orientation (XPBD)
 *   finalize   v, w from the pose change; restitution,      (A -> state,
 *              friction, sleeping                           instances)
 *
 * A box only ever changes its own pose; a contact between two boxes is seen
 * by both, and each takes its share by the generalized inverse masses.
 * Every pass binds at most four storage buffers (the OpenGL ES 3.1 minimum).
 */
#include "gpurigid.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"

#define GROUP 64
#define SLOTS 12      /* boxes per grid cell */
#define ITERATIONS 2  /* even: the result ends up in A */
_Static_assert(ITERATIONS % 2 == 0, "the solve passes alternate A -> B -> A");

enum { B_STATE, B_PA, B_PB, B_GRID, B_INST }; /* GFX_SSBO(1 + index) */

struct GpuRigid {
    GfxProg *blast, *integrate, *clear, *insert, *solve, *finalize;
    GfxBuf *state, *pa, *pb, *grid, *inst;
    int n, nx, ny, nz, ncells;
    float room[3], cube_half, light_radius, gravity, restitution, friction;
    float grid_origin[3], grid_inv;
    float blast_center[3], blast_strength;
    unsigned blast_seed;
};

typedef struct {
    float sim[4];     /* dt, gravity, boxes, restitution */
    float mat[4];     /* friction, solve parity, blast strength, blast seed */
    float room[4];    /* room half extents */
    float cube[4];    /* cube centre, half size */
    float cubeq[4];   /* cube rotation xyzw */
    float light[4];   /* light centre, radius */
    float blast[4];   /* blast centre */
    float grid[4];    /* grid origin, 1 / cell */
    int32_t dims[4];  /* grid nx, ny, nz, slots */
} RbUniforms;

static const char *RB_COMMON =
    "layout(local_size_x = 64) in;\n"
    "GFX_UBO(0) st_Uniforms {\n"
    "  vec4 uSim; vec4 uMat; vec4 uRoom; vec4 uCube; vec4 uCubeQ; vec4 uLight; vec4 uBlast; vec4 uGrid; ivec4 uDims;\n"
    "};\n"
    /* x: position, inverse mass; q: rotation xyzw; v: velocity, rest (>= 1: asleep);
     * w: angular velocity, material; h: half extents, bounding radius; ii: inverse inertia (box frame) */
    "struct Body { vec4 x; vec4 q; vec4 v; vec4 w; vec4 h; vec4 ii; };\n"
    "int bodyCount(){ return int(uSim.z); }\n"
    "vec3 qrot(vec4 q, vec3 v){ vec3 t = 2.0 * cross(q.xyz, v); return v + q.w * t + cross(q.xyz, t); }\n"
    "vec3 qinv(vec4 q, vec3 v){ return qrot(vec4(-q.xyz, q.w), v); }\n"
    "vec4 qmul(vec4 a, vec4 b){ return vec4(a.w * b.xyz + b.w * a.xyz + cross(a.xyz, b.xyz), a.w * b.w - dot(a.xyz, b.xyz)); }\n"
    "int cellCount(){ return uDims.x * uDims.y * uDims.z; }\n"
    "ivec3 cellOf(vec3 p){ return clamp(ivec3(floor((p - uGrid.xyz) * uGrid.w)), ivec3(0), uDims.xyz - 1); }\n"
    "int cellIndex(ivec3 c){ return (c.z * uDims.y + c.y) * uDims.x + c.x; }\n"
    "vec3 corner(int k){ return vec3((k & 1) != 0 ? 1.0 : -1.0, (k & 2) != 0 ? 1.0 : -1.0, (k & 4) != 0 ? 1.0 : -1.0); }\n";

static const char *RB_BLAST =
    "GFX_SSBO(1) StateBuf { Body st[]; };\n"
    "float hash(uint n){\n"
    "  n = (n << 13u) ^ n; n = n * (n * n * 15731u + 789221u) + 1376312589u;\n"
    "  return float(n & 0x7fffffffu) / 2147483647.0;\n"
    "}\n"
    "void main(){\n"
    "  int i = int(gl_GlobalInvocationID.x);\n"
    "  if (i >= bodyCount()) return;\n"
    "  Body b = st[i];\n"
    "  vec3 d = b.x.xyz - uBlast.xyz; float dist = length(d);\n"
    "  vec3 dir = (dist > 1e-3 ? d / dist : vec3(0.0, 1.0, 0.0)) * 0.7 + vec3(0.0, 1.0, 0.0);\n"
    "  uint s = uint(i) * 7u + uint(uMat.w) * 104729u;\n"
    "  float k = uMat.z * mix(0.6, 1.2, hash(s)) / (1.0 + 0.25 * dist);\n"
    "  vec3 spin = vec3(hash(s + 1u), hash(s + 2u), hash(s + 3u)) * 2.0 - 1.0;\n"
    "  st[i].v = vec4(b.v.xyz * (b.v.w >= 1.0 ? 0.0 : 1.0) + dir * k, 0.0);\n"
    "  st[i].w.xyz = b.w.xyz + spin * 12.0;\n"
    "}\n";

static const char *RB_INTEGRATE =
    "GFX_SSBO(1) StateBuf { Body st[]; };\n"
    "GFX_SSBO(2) PredA { vec4 pa[]; };\n"
    "void main(){\n"
    "  int i = int(gl_GlobalInvocationID.x);\n"
    "  if (i >= bodyCount()) return;\n"
    "  Body b = st[i];\n"
    "  float dt = uSim.x;\n"
    "  if (b.v.w >= 1.0) {\n"                                      /* asleep: immovable (w = 0) */
    "    pa[3 * i] = vec4(b.x.xyz, 0.0); pa[3 * i + 1] = b.q; pa[3 * i + 2] = vec4(0.0);\n"
    "    return;\n"
    "  }\n"
    "  vec3 v = b.v.xyz;\n"
    "  v.y -= uSim.y * dt;\n"
    "  st[i].v.xyz = v;\n"                                           /* kept for restitution */
    "  vec4 q = normalize(b.q + 0.5 * dt * qmul(vec4(b.w.xyz, 0.0), b.q));\n"
    "  pa[3 * i] = vec4(b.x.xyz + v * dt, b.x.w); pa[3 * i + 1] = q; pa[3 * i + 2] = vec4(0.0);\n"
    "}\n";

static const char *RB_CLEAR =
    "GFX_SSBO(4) GridBuf { uint grid[]; };\n"
    "void main(){\n"
    "  int c = int(gl_GlobalInvocationID.x);\n"
    "  if (c < cellCount()) grid[c] = 0u;\n"
    "}\n";

static const char *RB_INSERT =
    "GFX_SSBO(2) PredA { vec4 pa[]; };\n"
    "GFX_SSBO(4) GridBuf { uint grid[]; };\n"
    "void main(){\n"
    "  int i = int(gl_GlobalInvocationID.x);\n"
    "  if (i >= bodyCount()) return;\n"
    "  int c = cellIndex(cellOf(pa[3 * i].xyz));\n"
    "  uint k = atomicAdd(grid[c], 1u);\n"
    "  if (int(k) < uDims.w) grid[cellCount() + c * uDims.w + int(k)] = uint(i);\n"
    "}\n";

static const char *RB_SOLVE =
    "GFX_SSBO(1) StateBuf { Body st[]; };\n"
    "GFX_SSBO(2) PredA { vec4 pa[]; };\n"
    "GFX_SSBO(3) PredB { vec4 pb[]; };\n"
    "GFX_SSBO(4) GridBuf { uint grid[]; };\n"
    "vec4 P(int k){ return uMat.y < 0.5 ? pa[k] : pb[k]; }\n"
    "vec3 gPos, gIi, gDx, gDth, gN; vec4 gQ; float gInvM, gCnt;\n"
    "vec3 invI(vec4 q, vec3 ii, vec3 v){ return qrot(q, ii * qinv(q, v)); }\n"
    /* generalized inverse mass of a body at point x along n */
    "float genW(vec3 pos, vec4 q, float invM, vec3 ii, vec3 x, vec3 n){\n"
    "  if (invM == 0.0) return 0.0;\n"
    "  vec3 rn = cross(x - pos, n);\n"
    "  return invM + dot(rn, invI(q, ii, rn));\n"
    "}\n"
    /* this box at x must move along n by depth, its share given the other side's wOther */
    "void contact(vec3 x, vec3 n, float depth, float wOther){\n"
    "  float wi = genW(gPos, gQ, gInvM, gIi, x, n);\n"
    "  float lam = depth / max(wi + wOther, 1e-9);\n"
    "  gDx += n * (lam * gInvM);\n"
    "  gDth += invI(gQ, gIi, cross(x - gPos, n * lam));\n"
    "  gN += n; gCnt += 1.0;\n"
    "}\n"
    /* depth of x inside a box (centre c, rotation q, half size h), normal out of its nearest face */
    "float inBox(vec3 x, vec3 c, vec4 q, vec3 h, out vec3 n){\n"
    "  vec3 l = qinv(q, x - c), m = h - abs(l), ln;\n"
    "  n = vec3(0.0);\n"
    "  if (min(m.x, min(m.y, m.z)) <= 0.0) return 0.0;\n"
    "  float d;\n"
    "  if (m.x <= m.y && m.x <= m.z) { d = m.x; ln = vec3(l.x >= 0.0 ? 1.0 : -1.0, 0.0, 0.0); }\n"
    "  else if (m.y <= m.z) { d = m.y; ln = vec3(0.0, l.y >= 0.0 ? 1.0 : -1.0, 0.0); }\n"
    "  else { d = m.z; ln = vec3(0.0, 0.0, l.z >= 0.0 ? 1.0 : -1.0); }\n"
    "  n = qrot(q, ln);\n"
    "  return d;\n"
    "}\n"
    "void main(){\n"
    "  int i = int(gl_GlobalInvocationID.x);\n"
    "  if (i >= bodyCount()) return;\n"
    "  vec4 p = P(3 * i), r = P(3 * i + 1);\n"
    "  vec4 hb = st[i].h;\n"
    "  vec3 h = hb.xyz, n;\n"
    "  gPos = p.xyz; gQ = r; gInvM = p.w; gIi = st[i].ii.xyz;\n"
    "  gDx = vec3(0.0); gDth = vec3(0.0); gN = vec3(0.0); gCnt = 0.0;\n"
    "  bool wake = false;\n"
    "  float d;\n"
    /* the room's walls */
    "  for (int k = 0; k < 8; k++) {\n"
    "    vec3 x = gPos + qrot(gQ, corner(k) * h);\n"
    "    vec3 lo = -uRoom.xyz - x, hi = x - uRoom.xyz;\n"
    "    if (lo.x > 0.0) contact(x, vec3(1.0, 0.0, 0.0), lo.x, 0.0);\n"
    "    if (hi.x > 0.0) contact(x, vec3(-1.0, 0.0, 0.0), hi.x, 0.0);\n"
    "    if (lo.y > 0.0) contact(x, vec3(0.0, 1.0, 0.0), lo.y, 0.0);\n"
    "    if (hi.y > 0.0) contact(x, vec3(0.0, -1.0, 0.0), hi.y, 0.0);\n"
    "    if (lo.z > 0.0) contact(x, vec3(0.0, 0.0, 1.0), lo.z, 0.0);\n"
    "    if (hi.z > 0.0) contact(x, vec3(0.0, 0.0, -1.0), hi.z, 0.0);\n"
    "  }\n"
    /* the cube: points of this box inside it (corners, edges' and faces' middles), its corners in this box */
    "  vec3 cc = uCube.xyz; float ch = uCube.w;\n"
    "  if (length(gPos - cc) < ch * 1.7321 + hb.w) {\n"
    "    for (int k = 0; k < 27; k++) {\n"
    "      if (k == 13) continue;\n"
    "      vec3 s = vec3(float(k % 3), float((k / 3) % 3), float(k / 9)) - 1.0;\n"
    "      vec3 x = gPos + qrot(gQ, s * h);\n"
    "      d = inBox(x, cc, uCubeQ, vec3(ch), n);\n"
    "      if (d > 0.0) { contact(x, n, d, 0.0); wake = true; }\n"
    "    }\n"
    "    for (int k = 0; k < 8; k++) {\n"
    "      vec3 x = cc + qrot(uCubeQ, corner(k) * ch);\n"
    "      d = inBox(x, gPos, gQ, h, n);\n"
    "      if (d > 0.0) { contact(x, -n, d, 0.0); wake = true; }\n"
    "    }\n"
    "  }\n"
    /* the light: a sphere */
    "  {\n"
    "    vec3 l = qinv(gQ, uLight.xyz - gPos), c = clamp(l, -h, h), e = l - c;\n"
    "    float dist = length(e);\n"
    "    if (dist < uLight.w) {\n"
    "      vec3 ln = dist > 1e-6 ? -e / dist : vec3(0.0, -1.0, 0.0);\n"
    "      contact(gPos + qrot(gQ, c), qrot(gQ, ln), uLight.w - dist, 0.0);\n"
    "      wake = true;\n"
    "    }\n"
    "  }\n"
    /* the other boxes nearby: corners of each inside the other */
    "  ivec3 c0 = cellOf(gPos);\n"
    "  int nc = cellCount(), slots = uDims.w;\n"
    "  for (int z = max(c0.z - 1, 0); z <= min(c0.z + 1, uDims.z - 1); z++)\n"
    "  for (int y = max(c0.y - 1, 0); y <= min(c0.y + 1, uDims.y - 1); y++)\n"
    "  for (int x = max(c0.x - 1, 0); x <= min(c0.x + 1, uDims.x - 1); x++) {\n"
    "    int ci = cellIndex(ivec3(x, y, z));\n"
    "    int m = min(int(grid[ci]), slots);\n"
    "    for (int s = 0; s < m; s++) {\n"
    "      int j = int(grid[nc + ci * slots + s]);\n"
    "      if (j == i) continue;\n"
    "      vec4 pj = P(3 * j), rj = P(3 * j + 1), hj = st[j].h;\n"
    "      if (length(pj.xyz - gPos) >= hb.w + hj.w) continue;\n"
    "      vec3 iij = st[j].ii.xyz;\n"
    "      for (int k = 0; k < 8; k++) {\n"
    "        vec3 xi = gPos + qrot(gQ, corner(k) * h);\n"
    "        d = inBox(xi, pj.xyz, rj, hj.xyz, n);\n"
    "        if (d > 0.0) {\n"
    "          contact(xi, n, d, genW(pj.xyz, rj, pj.w, iij, xi, -n));\n"
    "          if (pj.w > 0.0 && d > 0.003) wake = true;\n"
    "        }\n"
    "        vec3 xj = pj.xyz + qrot(rj, corner(k) * hj.xyz);\n"
    "        d = inBox(xj, gPos, gQ, h, n);\n"
    "        if (d > 0.0) {\n"
    "          contact(xj, -n, d, genW(pj.xyz, rj, pj.w, iij, xj, n));\n"
    "          if (pj.w > 0.0 && d > 0.003) wake = true;\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  if (gInvM > 0.0 && gCnt > 0.0) {\n"                          /* the average of the corrections */
    "    gPos += gDx / gCnt;\n"
    "    gQ = normalize(gQ + 0.5 * qmul(vec4(gDth / gCnt, 0.0), gQ));\n"
    "  }\n"
    "  if (gInvM == 0.0 && wake) st[i].v.w = 0.0;\n"               /* asleep, and something moves into it */
    "  vec4 o0 = vec4(gPos, p.w), o2 = vec4(gN, gCnt);\n"
    "  if (uMat.y < 0.5) { pb[3 * i] = o0; pb[3 * i + 1] = gQ; pb[3 * i + 2] = o2; }\n"
    "  else { pa[3 * i] = o0; pa[3 * i + 1] = gQ; pa[3 * i + 2] = o2; }\n"
    "}\n";

static const char *RB_FINALIZE =
    "GFX_SSBO(1) StateBuf { Body st[]; };\n"
    "GFX_SSBO(2) PredA { vec4 pa[]; };\n"
    "GFX_SSBO(5) InstBuf { vec4 inst[]; };\n"
    "void main(){\n"
    "  int i = int(gl_GlobalInvocationID.x);\n"
    "  if (i >= bodyCount()) return;\n"
    "  Body b = st[i];\n"
    "  if (b.v.w >= 1.0) return;\n"                                 /* asleep: nothing changes */
    "  float dt = uSim.x;\n"
    "  vec4 p = pa[3 * i], r = pa[3 * i + 1], c = pa[3 * i + 2];\n"
    "  vec3 v = (p.xyz - b.x.xyz) / dt;\n"
    "  vec4 dq = qmul(r, vec4(-b.q.xyz, b.q.w));\n"
    "  vec3 w = 2.0 * dq.xyz / dt * (dq.w < 0.0 ? -1.0 : 1.0);\n"
    "  if (c.w > 0.0 && dot(c.xyz, c.xyz) > 1e-8) {\n"             /* touching something */
    "    vec3 n = normalize(c.xyz);\n"
    "    float vnOld = dot(b.v.xyz, n), vn = dot(v, n);\n"
    "    if (vnOld < -1.0) { v += n * (-uSim.w * vnOld - vn); vn = -uSim.w * vnOld; }\n" /* bounce off real impacts */
    "    vec3 t = v - n * vn;\n"
    "    float tl = length(t);\n"
    "    if (tl > 1e-6) v -= t / tl * min(tl, uMat.x * max(vn - vnOld, 0.0));\n" /* Coulomb */
    "    w *= max(0.0, 1.0 - 3.0 * dt);\n"
    "  }\n"
    "  w *= max(0.0, 1.0 - 0.15 * dt);\n"
    "  float rest = b.v.w;\n"                                        /* at rest for half a second: asleep */
    "  if (c.w > 0.0 && dot(v, v) < 0.02 && dot(w, w) < 0.1) rest += dt / 0.5; else rest = 0.0;\n"
    "  if (rest >= 1.0) { v = vec3(0.0); w = vec3(0.0); rest = 1.0; }\n"
    "  st[i].x = vec4(p.xyz, b.x.w);\n"
    "  st[i].q = r;\n"
    "  st[i].v = vec4(v, rest);\n"
    "  st[i].w = vec4(w, b.w.w);\n"
    "  inst[3 * i] = vec4(p.xyz, b.w.w);\n"
    "  inst[3 * i + 1] = r;\n"
    "  inst[3 * i + 2] = vec4(b.h.xyz, 0.0);\n"
    "}\n";

static GfxProg *cs(const char *label, const char *body) {
    const char *src[2] = {RB_COMMON, body};
    return gfx->compute(label, src, 2);
}

GpuRigid *gpurigid_create(const GpuRigidDesc *d, char *info, int infolen) {
    if (!gfx->has_compute()) {
        snprintf(info, (size_t)infolen, "compute shaders need OpenGL 4.3, OpenGL ES 3.1 or Vulkan");
        return NULL;
    }
    GpuRigid *g = calloc(1, sizeof *g);
    g->n = d->nbodies;
    memcpy(g->room, d->room_half, sizeof g->room);
    g->cube_half = d->cube_half;
    g->light_radius = d->light_radius;
    g->gravity = d->gravity;
    g->restitution = d->restitution;
    g->friction = d->friction;

    g->blast = cs("rigid-blast", RB_BLAST);
    g->integrate = cs("rigid-integrate", RB_INTEGRATE);
    g->clear = cs("rigid-clear", RB_CLEAR);
    g->insert = cs("rigid-insert", RB_INSERT);
    g->solve = cs("rigid-solve", RB_SOLVE);
    g->finalize = cs("rigid-finalize", RB_FINALIZE);
    if (!g->blast || !g->integrate || !g->clear || !g->insert || !g->solve || !g->finalize) {
        snprintf(info, (size_t)infolen, "compute shaders failed to compile");
        gpurigid_destroy(g);
        return NULL;
    }

    /* The boxes: mass and inertia of a solid box, a bounding sphere each. */
    size_t n = (size_t)(g->n ? g->n : 1);
    float *state = calloc(n * 24, sizeof(float)), *inst = calloc(n * 12, sizeof(float));
    float rmax = 0.05f;
    for (int i = 0; i < g->n; i++) {
        const PhysBody *b = &d->bodies[i];
        float *s = state + i * 24, *o = inst + i * 12;
        float hx = b->half[0], hy = b->half[1], hz = b->half[2];
        float m = d->density * 8.0f * hx * hy * hz, r = sqrtf(hx * hx + hy * hy + hz * hz);
        s[0] = b->pos[0]; s[1] = b->pos[1]; s[2] = b->pos[2]; s[3] = 1.0f / m;
        memcpy(s + 4, b->rot, 4 * sizeof(float));
        s[15] = b->material;
        s[16] = hx; s[17] = hy; s[18] = hz; s[19] = r;
        s[20] = 3.0f / (m * (hy * hy + hz * hz));
        s[21] = 3.0f / (m * (hx * hx + hz * hz));
        s[22] = 3.0f / (m * (hx * hx + hy * hy));
        memcpy(o, b->pos, 3 * sizeof(float));
        o[3] = b->material;
        memcpy(o + 4, b->rot, 4 * sizeof(float));
        memcpy(o + 8, b->half, 3 * sizeof(float));
        if (r > rmax) rmax = r;
    }
    /* Grid cells twice the largest bounding sphere: touching boxes are in neighbouring cells. */
    float cell = 2.0f * rmax;
    for (int a = 0; a < 3; a++) g->grid_origin[a] = -g->room[a] - cell;
    g->grid_inv = 1.0f / cell;
    g->nx = (int)ceilf(2.0f * g->room[0] / cell) + 2;
    g->ny = (int)ceilf(2.0f * g->room[1] / cell) + 2;
    g->nz = (int)ceilf(2.0f * g->room[2] / cell) + 2;
    g->ncells = g->nx * g->ny * g->nz;

    g->state = gfx->storage(state, n * 24 * sizeof(float));
    g->pa = gfx->storage(NULL, n * 12 * sizeof(float));
    g->pb = gfx->storage(NULL, n * 12 * sizeof(float));
    g->grid = gfx->storage(NULL, sizeof(uint32_t) * (size_t)g->ncells * (1 + SLOTS));
    g->inst = gfx->storage(inst, n * GFX_INST_STRIDE);
    free(state);
    free(inst);
    snprintf(info, (size_t)infolen, "compute shaders: %d bodies on the GPU (%dx%dx%d grid)", g->n, g->nx, g->ny,
             g->nz);
    return g;
}

void gpurigid_blast(GpuRigid *g, const float c[3], float strength) {
    if (!g) return;
    memcpy(g->blast_center, c, sizeof g->blast_center);
    g->blast_strength = strength;
}

static void run(GpuRigid *g, GfxProg *p, const RbUniforms *u, int items, int a, int b, int c, int d) {
    GfxDispatch dc = {.prog = p, .ubo = u, .ubo_size = sizeof *u, .groups = {(items + GROUP - 1) / GROUP, 1, 1}};
    GfxBuf *all[5] = {g->state, g->pa, g->pb, g->grid, g->inst};
    int use[4] = {a, b, c, d};
    for (int k = 0; k < 4; k++)
        if (use[k] >= 0) dc.buf[use[k]] = all[use[k]];
    gfx->dispatch(&dc);
}

void gpurigid_step(GpuRigid *g, float dt, const float cube_pos[3], const float cube_rot[4], const float light_pos[3]) {
    if (!g || dt <= 0 || !g->n) return;
    RbUniforms u = {
        .sim = {dt, g->gravity, (float)g->n, g->restitution},
        .mat = {g->friction, 0, g->blast_strength, (float)(g->blast_seed & 0xFFFFu)},
        .room = {g->room[0], g->room[1], g->room[2], 0},
        .cube = {cube_pos[0], cube_pos[1], cube_pos[2], g->cube_half},
        .cubeq = {cube_rot[0], cube_rot[1], cube_rot[2], cube_rot[3]},
        .light = {light_pos[0], light_pos[1], light_pos[2], g->light_radius},
        .blast = {g->blast_center[0], g->blast_center[1], g->blast_center[2], 0},
        .grid = {g->grid_origin[0], g->grid_origin[1], g->grid_origin[2], g->grid_inv},
        .dims = {g->nx, g->ny, g->nz, SLOTS},
    };
    if (g->blast_strength > 0) {
        run(g, g->blast, &u, g->n, B_STATE, -1, -1, -1);
        g->blast_strength = 0;
        g->blast_seed++;
    }
    run(g, g->integrate, &u, g->n, B_STATE, B_PA, -1, -1);
    run(g, g->clear, &u, g->ncells, B_GRID, -1, -1, -1);
    run(g, g->insert, &u, g->n, B_PA, B_GRID, -1, -1);
    for (int it = 0; it < ITERATIONS; it++) {
        u.mat[1] = (float)(it & 1); /* A -> B, B -> A */
        run(g, g->solve, &u, g->n, B_STATE, B_PA, B_PB, B_GRID);
    }
    run(g, g->finalize, &u, g->n, B_STATE, B_PA, B_INST, -1);
}

GfxBuf *gpurigid_instances(GpuRigid *g) { return g ? g->inst : NULL; }
int gpurigid_count(const GpuRigid *g) { return g ? g->n : 0; }

void gpurigid_destroy(GpuRigid *g) {
    if (!g) return;
    gfx->wait_idle();
    GfxProg *progs[] = {g->blast, g->integrate, g->clear, g->insert, g->solve, g->finalize};
    for (int i = 0; i < 6; i++) gfx->prog_free(progs[i]);
    GfxBuf *bufs[] = {g->state, g->pa, g->pb, g->grid, g->inst};
    for (int i = 0; i < 5; i++) gfx->buf_free(bufs[i]);
    free(g);
}
