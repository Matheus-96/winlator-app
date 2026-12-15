// Protocolo da ponte da Q3 (CoC Standalone): mod no Wine (x86) <-> app Android (fork do Winlator).
// Copia identica em coc-vr/src/cocvr/q3proto.h (origem) e winlator-vr/app/src/main/cpp/xrbridge/q3proto.h.
// TCP em 127.0.0.1:Q3_PORT. Mensagens do cliente: 1 byte de tipo + carga.
//   'S' (sem carga)       -> o servidor responde um Q3State
//   'F' + Q3Frame         -> dados do quadro que o mod vai apresentar (sem resposta)
//   'H' + Q3Haptic        -> vibracao de um controle (sem resposta)
//   'U' + Q3Sub + imagem  -> Q6: legenda 3D (sem resposta); a imagem so vem quando o texto muda (Q3Sub.bytes = w*h*4, 0 = so a transparencia)
// Faixa na imagem: ultimas Q3_STRIP_ROWS linhas da janela, a partir de x = 0 (o app a le e pinta essas linhas de preto). Desde a Qp-A2,
// a mesma faixa tambem nos outros tres cantos (o app descarta a imagem se diferirem = partes de quadros diferentes). 48 celulas de Q3_STRIP_CELL px:
// 8 bits do marcador Q3_STRIP_MARK, 32 bits de seq e 8 bits de verificacao (xor dos bytes de seq ^ 0x5A), MSB primeiro.
// Celula clara (255) = 1, escura (0) = 0. O app le seq e usa o Q3Frame de mesmo seq.
#pragma once
#include <stdint.h>

#define Q3_PORT 47777
#define Q3_STATE_MAGIC 0x53503451u /* "Q4PS": Q4 trouxe a pose das maos */
#define Q3_FRAME_MAGIC 0x52463451u /* "Q4FR": Q4 trouxe a vinheta */
#define Q3_REQ_STATE 'S'
#define Q3_MSG_FRAME 'F'
#define Q3_MSG_HAPTIC 'H'
#define Q3_MSG_SUB 'U'
#define Q3_SUB_MAGIC 0x42533651u /* "Q6SB" */
#define Q3_BTN_COUNT 11   /* mesma ordem de vr::Btn: A B X Y Menu LStick RStick LTrig RTrig LGrip RGrip */
#define Q3_STRIP_CELL 4
#define Q3_STRIP_ROWS 6
#define Q3_STRIP_BITS 48
#define Q3_STRIP_MARK 0xB2u

#define Q3_MODE_NONE 0
#define Q3_MODE_STEREO 1   /* metade esquerda = olho esquerdo, direita = direito; camada de projecao */
#define Q3_MODE_PANEL 2    /* imagem inteira num quad parado no espaco LOCAL */

#pragma pack(push, 4)
typedef struct Q3State {
    uint32_t magic;
    uint32_t frame;          // quadro do laco OpenXR
    int64_t displayTime;     // XrTime (ns) previsto para o quadro
    float head[7];           // VIEW em LOCAL: pos xyz (m), quat xyzw
    float eye[2][7];         // olhos (xrLocateViews) em LOCAL
    float fov[2][4];         // angleLeft, angleRight, angleUp, angleDown (rad)
    uint32_t sessionState;   // XrSessionState
    uint32_t flags;          // bit0: cabeca valida; bit1: imagem da janela em uso; bit2: controles com foco; bit3/bit4: pose da mao esquerda/direita valida; bits 5-7: nivel de clock pedido + 1 (0 = nenhum)
    float stick[4];          // lx ly rx ry (-1..1, y > 0 = frente)
    uint32_t buttons;        // bit i = botao i apertado
    uint32_t presses[Q3_BTN_COUNT];   // bordas de subida acumuladas
    float trigger[2], squeeze[2];      // [0] = esquerda
    float hand[2][7];        // Q4: por mao, posicao do grip (xyz) + orientacao do aim (quat xyzw), em LOCAL no displayTime
} Q3State;

typedef struct Q3Frame {
    uint32_t magic;
    uint32_t seq;
    uint32_t mode;           // Q3_MODE_*
    float eye[2][7];         // pose (LOCAL) com que cada olho foi desenhado: pos xyz, quat xyzw
    float tanH, tanV;        // meia-abertura simetrica da projecao dos dois olhos
    float quad[7];           // painel: pose em LOCAL
    float quadSize[2];       // painel: largura, altura (m)
    float vignette;          // Q4: alvo da vinheta de conforto (0 = sem, 1 = maxima); o app suaviza
} Q3Frame;

typedef struct Q3Haptic {
    uint32_t hand;           // 0 = esquerda
    float amplitude;         // 0..1
    float seconds;
} Q3Haptic;
typedef struct Q3Sub {
    uint32_t magic;
    uint32_t serial;
    float alpha;             // 0 = esconde; 0..1 = opacidade (fade em passos de 0,1)
    uint32_t bytes;          // tamanho da imagem RGBA (pre-multiplicada, linhas de cima para baixo) que segue; 0 = mantem a anterior
    uint32_t w, h;
    float distM, pitchDeg, widthM, followDeg;   // [Subtitles] DistanceCm/100, PitchDeg, WidthCm/100, FollowDeg
} Q3Sub;
#pragma pack(pop)

#ifdef __cplusplus
static_assert(sizeof(Q3State) == 140 + 16 + 4 + 4 * Q3_BTN_COUNT + 16 + 56, "Q3State");
static_assert(sizeof(Q3Frame) == 12 + 56 + 8 + 28 + 8 + 4, "Q3Frame");
static_assert(sizeof(Q3Haptic) == 12, "Q3Haptic");
static_assert(sizeof(Q3Sub) == 40, "Q3Sub");
#endif
