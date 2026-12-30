#ifndef BL2PROF_NIDS_H
#define BL2PROF_NIDS_H

/* Function NIDs, taken from vita-headers db.yml. If a hook fails to install,
 * check them against $VITASDK/share/vita-headers/db first. */
#define NID_sceDisplaySetFrameBuf       0x7A410B64
#define NID_sceDisplayWaitVblankStart   0x5795E898
#define NID_sceGxmDisplayQueueAddEntry  0xEC5C26B5
#define NID_sceGxmInitialize            0xB0F1E4EC
#define NID_sceKernelCreateThread       0xC5C11EE7
#define NID_sceGxmBeginScene            0x8734FF4E
#define NID_sceGxmEndScene              0xFE300E2F
#define NID_sceGxmFinish                0x0733D8AE
#define NID_sceGxmNotificationWait      0x9F448E79
#define NID_sceGxmSetViewport           0x3EB3380B
#define NID_sceGxmDraw                  0xBC059AFC
#define NID_sceGxmSetFragmentProgram    0xAD2F48D9
#define NID_sceGxmSetFragmentTexture    0x29C34DF5
#define NID_sceGxmColorSurfaceInit      0xED0F6E25
#define NID_sceGxmCreateRenderTarget    0x207AF96B
#define NID_sceGxmSetVertexStream       0x895DF2E9
#define NID_sceGxmReserveVertexDefaultUniformBuffer   0x97118913
#define NID_sceGxmReserveFragmentDefaultUniformBuffer 0x7B1FABB6

#endif
