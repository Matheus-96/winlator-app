// Protocolo da ponte da Q2 (CoC Standalone): DLL x86 no Wine <-> app Android (fork do Winlator).
// TCP em 127.0.0.1:Q2_PORT. O cliente manda 1 byte 'P'; o servidor responde um Q2Pose.
// Copia identica em winlator-vr/app/src/main/cpp/xrbridge/q2proto.h.
#pragma once
#include <stdint.h>

#define Q2_PORT 47777
#define Q2_MAGIC 0x53503251u /* "Q2PS" */
#define Q2_REQ_POSE 'P'

#pragma pack(push, 4)
typedef struct Q2Pose {
    uint32_t magic;
    uint32_t frame;        // quadro do laco OpenXR
    int64_t displayTime;   // XrTime (ns) previsto para o quadro
    float head[7];         // VIEW em LOCAL: pos xyz (m), quat xyzw
    float eye[2][7];       // olhos (xrLocateViews) em LOCAL
    float fov[2][4];       // angleLeft, angleRight, angleUp, angleDown (rad)
    uint32_t sessionState; // XrSessionState
    uint32_t flags;        // bit0: pose da cabeca valida; bit1: imagem da janela em uso
} Q2Pose;
#pragma pack(pop)

#ifdef __cplusplus
static_assert(sizeof(Q2Pose) == 140, "Q2Pose");
#endif
