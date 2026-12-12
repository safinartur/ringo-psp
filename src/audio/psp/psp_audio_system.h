#ifndef _BS_PSP_AUDIO_SYSTEM_H_
#define _BS_PSP_AUDIO_SYSTEM_H_

#include "common.h"
#include "audio_system.h"

#include <stdint.h>
#include <stdbool.h>
#include "stdio_compat.h"
#include <pspkernel.h>

#define MAX_PSP_SOUND_INSTANCES 64
#define PSP_SOUND_INSTANCE_ID_BASE 100000
#define LRU_CACHE_SIZE 64
#define MIX_BUFFER_SAMPLES 512
#define PSP_AUDIO_OUTPUT_FREQ 22050

// Streaming music: read mu-law in chunks, double-buffered
// Each buffer holds STREAM_DECODE_SAMPLES decoded PCM samples
#define MAX_MUSIC_STREAMS 4
#define PSP_AUDIO_STREAM_INDEX_BASE 300000
#define STREAM_DECODE_SAMPLES 8192 // samples per buffer, read from SOUNDS.BIN as one mu-law byte each

// Maximum size of a single cached SFX (mu-law, 1 byte per sample: ~6 s). Anything larger is streamed.
#define PSP_SFX_CACHE_MAX_BYTES (128 * 1024)
// Total budget of the SFX cache (part of the 23 MB memory budget, see src/psp/main.c)
#define PSP_SFX_CACHE_BUDGET_BYTES (768 * 1024)

// ===[ SOUNDBNK.BIN Structs ]===

typedef struct {
    uint16_t audoIndex; // index into AUDO table, 0xFFFF = unmapped
    uint32_t flags;
    int16_t volume;     // fixed-point: original float * 256
    int16_t pitch;      // fixed-point: original float * 256
} PspSondEntry;

typedef struct {
    uint32_t dataOffset; // byte offset in SOUNDS.BIN
    uint32_t dataSize;   // bytes in SOUNDS.BIN
    uint16_t sampleRate;
    uint8_t channels;
    uint8_t bitsPerSample;
    uint8_t format;      // 0=PCM, 1=IMA ADPCM
    uint32_t sampleCount; // decoded samples per channel; length in seconds = sampleCount / sampleRate
} PspAudoEntry;

// ===[ SOUNDBNK.BIN MUS (Streamed Music) Structs ]===

#define MAX_MUS_ENTRIES 256

typedef struct {
    char* name;              // path string (e.g. "mus/field_of_hopes.ogg")
    uint32_t dataOffset;     // byte offset in SOUNDS.BIN
    uint32_t dataSize;       // bytes in SOUNDS.BIN
    uint16_t sampleRate;
    uint8_t channels;
    uint8_t format;          // 0=PCM, 1=IMA ADPCM
    uint32_t sampleCount;    // decoded samples per channel; length in seconds = sampleCount / sampleRate
} PspMusEntry;

// ===[ LRU Decoded PCM Cache ]===

typedef struct {
    int32_t audoIndex;         // -1 = empty slot
    uint8_t* pcmData;          // mu-law samples
    uint32_t pcmSampleCount;   // number of mono samples
    uint32_t pcmDataBytes;
    uint32_t lastAccessCounter;
} DecodedPcmEntry;

// ===[ Sound Instance ]===

typedef struct {
    bool active;
    int32_t soundIndex;   // SOND resource index
    int32_t audoIndex;    // AUDO resource index
    int32_t instanceId;   // unique ID returned to GML
    int32_t priority;
    bool loop;
    bool paused;

    // Playback position (32.32 fixed-point for fractional sample stepping)
    uint32_t positionInt;
    uint32_t positionFrac;
    uint32_t totalSamples;

    // Pitch
    float pitch;          // runtime pitch set by GML
    float sondPitch;      // SOND resource pitch (fixed-point / 256)

    // Gain / volume
    float currentGain;
    float targetGain;
    float startGain;
    float fadeTimeRemaining;
    float fadeTotalTime;
    float sondVolume;     // SOND resource volume (fixed-point / 256)
    bool spatial;
    float spatialX, spatialY, spatialZ;
    float velocityX, velocityY, velocityZ;
    float falloffRef, falloffMax, falloffFactor;
} PspSoundInstance;

// ===[ Streaming Music Instance ]===

typedef struct {
    bool active;
    int32_t soundIndex;
    int32_t audoIndex;
    int32_t instanceId;
    int32_t priority;
    bool loop;
    bool paused;

    // Gain / volume (same fields as PspSoundInstance)
    float currentGain;
    float targetGain;
    float startGain;
    float fadeTimeRemaining;
    float fadeTotalTime;
    float sondVolume;
    float pitch;
    float sondPitch;
    bool spatial;
    float spatialX, spatialY, spatialZ;
    float velocityX, velocityY, velocityZ;
    float falloffRef, falloffMax, falloffFactor;

    // ADPCM file streaming state
    uint32_t fileOffset;      // current read position in SOUNDS.BIN
    uint32_t fileStartOffset; // start offset of this track in SOUNDS.BIN
    uint32_t fileEndOffset;   // end offset (fileStartOffset + dataSize)

    // IMA ADPCM decoder state (persists across chunks)
    int32_t decoderPredictor;
    int32_t decoderStepIndex;

    // Double-buffered decoded PCM
    int16_t buffers[2][STREAM_DECODE_SAMPLES];
    uint32_t bufferSampleCount[2]; // actual samples decoded in each buffer (may be < STREAM_DECODE_SAMPLES at end of track)
    int activeBuffer;              // which buffer the mixer is reading from (0 or 1)
    uint32_t readPosition;         // integer sample position within the active buffer
    uint32_t readPositionFrac;     // fractional part (32-bit) for pitch resampling
    bool needsRefill;              // true when the back buffer needs to be filled
    bool endOfTrack;               // true when we've read all ADPCM data
} PspMusicStream;

// ===[ PSP Audio System ]===

typedef struct {
    AudioSystem base;

    // SOUNDBNK.BIN index
    uint16_t sondEntryCount;
    uint16_t audoEntryCount;
    uint16_t musEntryCount;
    PspSondEntry* sondEntries;
    PspAudoEntry* audoEntries;
    PspMusEntry* musEntries;

    // SOUNDS.BIN file handle (streamed on demand, not loaded into RAM)
    FILE* soundsFile;

    // LRU decoded PCM cache (for short embedded SFX)
    DecodedPcmEntry cacheEntries[LRU_CACHE_SIZE];
    uint32_t cacheAccessCounter;

    // SFX instance slots (embedded sounds, fully decoded in LRU cache)
    PspSoundInstance instances[MAX_PSP_SOUND_INSTANCES];
    int32_t nextInstanceCounter;

    // Streaming music slots (non-embedded sounds, double-buffered from disc)
    PspMusicStream musicStreams[MAX_MUSIC_STREAMS];

    // Mixer output buffers (stereo interleaved), double-buffered for the SRC channel
    int16_t outputBuffers[2][MIX_BUFFER_SAMPLES * 2] __attribute__((aligned(64)));

    // Mixer accumulator (int32 mono; duplicated to L/R at clamp step)
    int32_t mixAccum[MIX_BUFFER_SAMPLES];

    float masterGain;
    bool initialized;

    char* baseDir;          // folder of data.win, where SOUNDBNK.BIN and SOUNDS.BIN are
    uint32_t cacheBytes;    // bytes held by cacheEntries
    uint32_t resumeSeen;    // pspResumeCount when soundsFile was opened
    SceUID thread;
    volatile bool threadRunning;
    SceLwMutexWorkarea lwMutex;
    int32_t mutex;          // -1 until lwMutex is created
} PspAudioSystem;

PspAudioSystem* PspAudioSystem_create(const char* dataWinPath);

#endif /* _BS_PSP_AUDIO_SYSTEM_H_ */
