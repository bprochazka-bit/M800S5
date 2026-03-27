/*
 * silent.c - LD_PRELOAD shim to silence audio prompts on MC800S5/JM800S5
 *
 * Intercepts MsgPlayAudioFileStart and SetPlayAudioFileStart from libtools.so.
 * Both functions send IPC messages to media_server to play audio files.
 * We replace them with no-ops, silencing all audio prompts while leaving
 * the microphone capture path (MI_AI) completely untouched.
 *
 * Build (ARM static-friendly, uClibc-safe):
 *   arm-linux-gnueabihf-gcc -O2 -shared -fPIC -nostdlib \
 *       -o silent.so silent.c
 *
 * Usage (from /mnt/nand/startup.sh, after services start):
 *   inject comm_server silent.so
 *   inject media_server silent.so  (catches SetPlayAudioFileStart)
 */

/* Intercept MsgPlayAudioFileStart - called by comm_server via libtools */
int MsgPlayAudioFileStart(void *filename, int a1, int a2, int a3)
{
    (void)filename; (void)a1; (void)a2; (void)a3;
    return 0;
}

/* Intercept SetPlayAudioFileStart - lower-level call in media_server */
int SetPlayAudioFileStart(void *filename, int a1, int a2, int a3)
{
    (void)filename; (void)a1; (void)a2; (void)a3;
    return 0;
}

/* Intercept SetPlayAudioMultiFileStart for good measure */
int SetPlayAudioMultiFileStart(void *a0, int a1, int a2, int a3)
{
    (void)a0; (void)a1; (void)a2; (void)a3;
    return 0;
}
