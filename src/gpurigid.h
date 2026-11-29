// SPDX-License-Identifier: MIT
/*
 * The compute-shader engine for the cube scene's debris: rigid boxes in a
 * room, pushed around by the kinematic cube and light, simulated entirely
 * on the GPU with gfx compute shaders (OpenGL 4.3, OpenGL ES 3.1, Vulkan).
 *
 * Extended position-based dynamics for rigid bodies (Müller et al. 2020)
 * with Jacobi iterations: each substep predicts every body's pose, finds its
 * contacts (box corners against the walls, the other boxes and the cube,
 * the cube's corners against the box, the box against the light) through a
 * uniform grid, corrects position and orientation by each contact's
 * generalized inverse mass, then derives the velocities, with restitution,
 * Coulomb friction and sleeping.  The boxes never come back to the CPU: the
 * last pass writes the instance buffer they are drawn from.
 */
#ifndef GPURIGID_H
#define GPURIGID_H

#include "gfx.h"
#include "physics.h"

typedef struct GpuRigid GpuRigid;

typedef struct {
    float room_half[3];
    float cube_half, light_radius;
    const PhysBody *bodies;
    int nbodies;
    float gravity, restitution, friction, density;
} GpuRigidDesc;

/* NULL when compute shaders are unavailable (OpenGL ES 3.0); `info` says. */
GpuRigid *gpurigid_create(const GpuRigidDesc *d, char *info, int infolen);
/* One substep, with the kinematic cube and light where they are at its end.
 * Records compute work: inside a frame. */
void gpurigid_step(GpuRigid *g, float dt, const float cube_pos[3], const float cube_rot_xyzw[4],
                   const float light_pos[3]);
void gpurigid_blast(GpuRigid *g, const float center[3], float strength); /* with the next step */
GfxBuf *gpurigid_instances(GpuRigid *g); /* GFX_INST_STRIDE per body */
int gpurigid_count(const GpuRigid *g);
void gpurigid_destroy(GpuRigid *g);

#endif
