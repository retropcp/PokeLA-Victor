#pragma once
#include <stdint.h>
#include <stdbool.h>

#define PLA_WORLD_TAGS 8
#define PLA_WILD_NOTICES 24
typedef struct { float at[3]; bool busy; } WildNotice;
typedef struct {
    uint64_t uid;
    float head[3], opacity;
} WorldTag;

#ifdef __cplusplus
extern "C" {
#endif
void pla_world_camera(const float vp[16]);
bool pla_tag_camera(float vp[16], float *aspect);
int pla_wild_notices(WildNotice out[PLA_WILD_NOTICES]);
int pla_world_tags(WorldTag out[PLA_WORLD_TAGS]);
#ifdef __cplusplus
}
#endif
