/* flaco. Copyright (c) 2026 Jorge Jimenez Ibarra. MIT licence: see LICENSE. */
/* flaco on several threads. Optional: src/flaco.c starts no thread and needs none of this. This
 * file and flaco_mt.c put the encoder's blocks on a number of threads (POSIX threads, or the
 * Windows ones) and write the frames in the stream's order.
 *
 * The bytes written are those the encoder writes on one thread, for every level, block size and
 * number of threads: FLAC's blocks do not depend on one another, and each is coded by the same
 * code from the same samples. A file made with 16 threads can be compared byte for byte with
 * one made with 1.
 *
 * No malloc here either: the caller supplies the memory, flaco_mt_mem() says how much.
 * The write function and on_frame are only ever called on the thread that calls
 * flaco_mt_encode* and flaco_mt_finish, in the stream's order. One FlacoMt is used from one
 * thread at a time. */
#ifndef FLACO_MT_H
#define FLACO_MT_H
#include "flaco.h"

#define FLACO_MT_MAX_THREADS 256

typedef struct FlacoMt FlacoMt;

/* Processors this program can run on at once (1 if that cannot be told). */
unsigned flaco_mt_cpus(void);

/* Bytes of memory needed for this configuration on this many threads. 0 if either is not valid.
 * `threads` counts the calling thread, which codes blocks too while it has nothing to hand over
 * or to write: with 4, three threads are started. FLACO_NO_BUFFER in the flags has no meaning
 * here and is ignored. */
size_t flaco_mt_mem(const FlacoConfig *c, unsigned threads);

/* Starts the threads. mem: flaco_mt_mem(c, threads) bytes, which hold everything, *m too. Returns 0
 * or a negative FLACO_ERR_ (FLACO_ERR_STATE if a thread could not be started). After a 0,
 * flaco_mt_finish() has to be called, whatever happens in between: it ends the threads. */
int flaco_mt_init(FlacoMt **m, const FlacoConfig *c, unsigned threads, void *mem, size_t mem_bytes,
                  flaco_write_fn write, void *user);

/* As Flaco's on_frame: called after each frame, in order, with the write function's `user`. */
void flaco_mt_on_frame(FlacoMt *m, void (*on_frame)(void *user, uint64_t sample, uint64_t offset,
                                                    uint32_t samples, uint32_t bytes));

/* As flaco_streaminfo: before the first frame, and again after flaco_mt_finish. */
void flaco_mt_streaminfo(const FlacoMt *m, uint8_t out[34]);

/* As flaco_encode, flaco_encode_s16 and flaco_encode_pcm: any number of frames per call; frames
 * taken, or a negative error. A stream is fed through one of the three throughout. The samples
 * are copied before the call returns. */
long flaco_mt_encode(FlacoMt *m, const int32_t *pcm, size_t frames);
long flaco_mt_encode_s16(FlacoMt *m, const int16_t *pcm, size_t frames);
long flaco_mt_encode_pcm(FlacoMt *m, const void *bytes, size_t frames);

/* End of the stream: codes and writes what is left, ends the threads. 0 or a negative error. */
int flaco_mt_finish(FlacoMt *m);

#endif
