/* Replace glibc's float libm in kvg-tool with kvg_math.h, the same code the
 * tiles and BlackParrot run, so the reference image is bit-exact. */
#include "kvg_math.h"

float sinf(float x) { return kvgm_sinf(x); }
float cosf(float x) { return kvgm_cosf(x); }
float atanf(float x) { return kvgm_atanf(x); }
float atan2f(float y, float x) { return kvgm_atan2f(y, x); }
float powf(float x, float y) { return kvgm_powf(x, y); }
float asinf(float x) { return kvgm_asinf(x); }
float acosf(float x) { return kvgm_acosf(x); }
