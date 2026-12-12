#include "psp_audio_system.h"
#include "fmod/fmod.h"
#include "utils.h"

#include "stdio_compat.h"
#include <stdlib.h>
#include "string_compat.h"
#include <inttypes.h>
#include <math.h>
#include <pspkernel.h>
#include <pspaudio.h>
#include "../../psp/psp_fpu.h"

#include "psp_power.h"

// Ported from the PS2 audio system. Differences: the sound bank is G.711 mu-law (8 bits per sample) instead of
// IMA ADPCM, so cached sounds stay compressed in RAM and are expanded with a table while mixing; output goes
// through a sceAudio SRC channel fed by a mixer thread; a mutex guards the shared state; and the SFX cache has
// a byte budget so it fits the PSP-1000 memory budget.

// ===[ mu-law ]===

static int16_t MULAW_TABLE[256];

static void buildMulawTable(void) {
    repeat(256, i) {
        uint8_t u = (uint8_t) ~i;
        int32_t t = ((u & 0x0F) << 3) + 0x84;
        t <<= (u & 0x70) >> 4;
        MULAW_TABLE[i] = (int16_t) ((u & 0x80) ? (0x84 - t) : (t - 0x84));
    }
}

// ===[ Sleep/resume ]===

// SOUNDS.BIN has to be reopened after the console wakes up: handles opened before sleeping are no longer valid.
// Every read goes through streamFillBuffer or cacheInsert, which call this first (always under the audio lock).
static FILE* openBankFile(PspAudioSystem* psp, const char* name);

static void refreshSoundsFile(PspAudioSystem* psp) {
    pspWaitAwake();
    if (psp->resumeSeen == pspResumeCount || psp->soundsFile == nullptr) return;
    psp->resumeSeen = pspResumeCount;
    fclose(psp->soundsFile);
    psp->soundsFile = openBankFile(psp, "SOUNDS.BIN");
    if (psp->soundsFile != nullptr) setvbuf(psp->soundsFile, nullptr, _IOFBF, 16 * 1024);
    logInfo("PSPAudioSystem: Reopened SOUNDS.BIN after resume\n");
}

// ===[ Locking ]===

static void lockAudio(PspAudioSystem* psp) {
    if (psp->mutex >= 0) sceKernelLockLwMutex(&psp->lwMutex, 1, nullptr);
}

static void unlockAudio(PspAudioSystem* psp) {
    if (psp->mutex >= 0) sceKernelUnlockLwMutex(&psp->lwMutex, 1);
}

static FILE* openBankFile(PspAudioSystem* psp, const char* name) {
    size_t dirLen = strlen(psp->baseDir);
    char* path = safeMalloc(dirLen + strlen(name) + 1);
    memcpy(path, psp->baseDir, dirLen);
    strcpy(path + dirLen, name);
    FILE* f = fopen(path, "rb");
    if (f == nullptr) logWarn("PSPAudioSystem: Could not open %s\n", path);
    free(path);
    return f;
}

// ===[ SOUNDBNK.BIN Parser ]===

static void parseSoundBank(PspAudioSystem* psp) {
    FILE* f = openBankFile(psp, "SOUNDBNK.BIN");
    if (f == nullptr) return;

    // Header: version(u8) + sondEntryCount(u16) + audoEntryCount(u16) + musEntryCount(u16) = 7 bytes
    uint8_t version;
    fread(&version, 1, 1, f);
    fread(&psp->sondEntryCount, 2, 1, f);
    fread(&psp->audoEntryCount, 2, 1, f);
    fread(&psp->musEntryCount, 2, 1, f);

    logInfo("PSPAudioSystem: SOUNDBNK v%d, %d SOND entries, %d AUDO entries, %d MUS entries\n", version, psp->sondEntryCount, psp->audoEntryCount, psp->musEntryCount);

    // Parse SOND entries (12 bytes each)
    psp->sondEntries = safeMalloc(psp->sondEntryCount * sizeof(PspSondEntry));
    for (int i = 0; psp->sondEntryCount > i; i++) {
        uint8_t buf[12];
        fread(buf, 12, 1, f);
        psp->sondEntries[i].audoIndex = *(uint16_t*) &buf[0];
        psp->sondEntries[i].flags     = *(uint32_t*) &buf[2];
        psp->sondEntries[i].volume    = *(int16_t*)  &buf[6];
        psp->sondEntries[i].pitch     = *(int16_t*)  &buf[8];
        // buf[10..11] reserved
    }

    // Parse AUDO entries (20 bytes each)
    psp->audoEntries = safeMalloc(psp->audoEntryCount * sizeof(PspAudoEntry));
    for (int i = 0; psp->audoEntryCount > i; i++) {
        uint8_t buf[20];
        fread(buf, 20, 1, f);
        psp->audoEntries[i].dataOffset    = *(uint32_t*) &buf[0];
        psp->audoEntries[i].dataSize      = *(uint32_t*) &buf[4];
        psp->audoEntries[i].sampleRate    = *(uint16_t*) &buf[8];
        psp->audoEntries[i].channels      = buf[10];
        psp->audoEntries[i].bitsPerSample = buf[11];
        psp->audoEntries[i].format        = buf[12];
        // buf[13..15] reserved
        psp->audoEntries[i].sampleCount   = *(uint32_t*) &buf[16];
    }

    // Parse MUS string table + MUS entries
    psp->musEntries = safeMalloc(psp->musEntryCount * sizeof(PspMusEntry));

    // First pass: read the string table (u8 nameLength + name bytes per entry)
    repeat(psp->musEntryCount, i) {
        uint8_t nameLen;
        fread(&nameLen, 1, 1, f);
        char* name = safeMalloc(nameLen + 1);
        fread(name, 1, nameLen, f);
        name[nameLen] = '\0';
        psp->musEntries[i].name = name;
    }

    // Second pass: read the MUS entries (16 bytes each)
    repeat(psp->musEntryCount, i) {
        uint8_t buf[16];
        fread(buf, 16, 1, f);
        psp->musEntries[i].dataOffset  = *(uint32_t*) &buf[0];
        psp->musEntries[i].dataSize    = *(uint32_t*) &buf[4];
        psp->musEntries[i].sampleRate  = *(uint16_t*) &buf[8];
        psp->musEntries[i].channels    = buf[10];
        psp->musEntries[i].format      = buf[11];
        psp->musEntries[i].sampleCount = *(uint32_t*) &buf[12];
    }

    if (psp->musEntryCount > 0) {
        logInfo("PSPAudioSystem: Loaded %d MUS entries\n", psp->musEntryCount);
    }

    fclose(f);
}

// ===[ SOUNDS.BIN File Handle ]===

static void openSoundsBin(PspAudioSystem* psp) {
    // SOUNDS.BIN is always alongside the ELF on the boot device, not in the FileSystem mappings
    // We keep the file handle open and read on demand to avoid loading everything into EE RAM
    psp->resumeSeen = pspResumeCount;
    psp->soundsFile = openBankFile(psp, "SOUNDS.BIN");
    if (psp->soundsFile == nullptr) return;
    setvbuf(psp->soundsFile, nullptr, _IOFBF, 16 * 1024);
}

// ===[ LRU Decoded PCM Cache (SFX) ]===

static DecodedPcmEntry* cacheGet(PspAudioSystem* psp, int32_t audoIndex) {
    for (int i = 0; LRU_CACHE_SIZE > i; i++) {
        if (psp->cacheEntries[i].audoIndex == audoIndex) {
            psp->cacheEntries[i].lastAccessCounter = ++psp->cacheAccessCounter;
            return &psp->cacheEntries[i];
        }
    }
    return nullptr;
}

static bool cacheIsInUse(PspAudioSystem* psp, int32_t audoIndex) {
    repeat(MAX_PSP_SOUND_INSTANCES, i) {
        if (psp->instances[i].active && psp->instances[i].audoIndex == audoIndex) {
            return true;
        }
    }
    return false;
}

static DecodedPcmEntry* cacheInsert(PspAudioSystem* psp, int32_t audoIndex) {
    refreshSoundsFile(psp);
    PspAudoEntry* audo = &psp->audoEntries[audoIndex];

    // mu-law: one byte per sample, kept compressed in the cache
    uint32_t sampleCount = audo->dataSize;
    uint32_t pcmBytes = audo->dataSize;

    // Free unused entries until the new sound fits in the byte budget
    while (psp->cacheBytes + pcmBytes > PSP_SFX_CACHE_BUDGET_BYTES) {
        DecodedPcmEntry* victim = nullptr;
        for (int i = 0; LRU_CACHE_SIZE > i; i++) {
            DecodedPcmEntry* entry = &psp->cacheEntries[i];
            if (0 > entry->audoIndex || cacheIsInUse(psp, entry->audoIndex)) continue;
            if (victim == nullptr || victim->lastAccessCounter > entry->lastAccessCounter) victim = entry;
        }
        if (victim == nullptr) return nullptr;
        free(victim->pcmData);
        victim->pcmData = nullptr;
        psp->cacheBytes -= victim->pcmDataBytes;
        victim->audoIndex = -1;
    }

    // Find a free slot
    DecodedPcmEntry* slot = nullptr;
    for (int i = 0; LRU_CACHE_SIZE > i; i++) {
        if (0 > psp->cacheEntries[i].audoIndex) {
            slot = &psp->cacheEntries[i];
            break;
        }
    }

    // No free slot: evict LRU entry not in active use
    if (slot == nullptr) {
        uint32_t oldestAccess = UINT32_MAX;
        for (int i = 0; LRU_CACHE_SIZE > i; i++) {
            DecodedPcmEntry* entry = &psp->cacheEntries[i];
            if (!cacheIsInUse(psp, entry->audoIndex) && oldestAccess > entry->lastAccessCounter) {
                oldestAccess = entry->lastAccessCounter;
                slot = entry;
            }
        }

        if (slot == nullptr) {
            // logWarn("PSPAudioSystem: Cache full, all entries in use! Cannot decode audoIndex %" PRId32 "\n", audoIndex);
            return nullptr;
        }

        // Free the evicted entry's PCM data
        free(slot->pcmData);
        psp->cacheBytes -= slot->pcmDataBytes;
    }

    // Read the mu-law data from SOUNDS.BIN on demand
    slot->pcmData = safeMalloc(pcmBytes);
    fseek(psp->soundsFile, (long) audo->dataOffset, SEEK_SET);
    fread(slot->pcmData, 1, pcmBytes, psp->soundsFile);
    psp->cacheBytes += pcmBytes;

    slot->audoIndex = audoIndex;
    slot->pcmSampleCount = sampleCount;
    slot->pcmDataBytes = pcmBytes;
    slot->lastAccessCounter = ++psp->cacheAccessCounter;

    return slot;
}

// ===[ Streaming Music ]===

// Fill one buffer of a music stream by reading ADPCM from SOUNDS.BIN and decoding
static void streamFillBuffer(PspAudioSystem* psp, PspMusicStream* stream, int bufferIndex) {
    refreshSoundsFile(psp);
    if (stream->fileOffset >= stream->fileEndOffset) {
        // No more data to read
        stream->bufferSampleCount[bufferIndex] = 0;
        return;
    }

    // How many bytes (= samples) remain for this track?
    uint32_t remaining = stream->fileEndOffset - stream->fileOffset;
    uint32_t toRead = STREAM_DECODE_SAMPLES;
    if (toRead > remaining) toRead = remaining;

    // Read the chunk into the second half of the buffer and expand it forwards: sample i writes bytes 2i..2i+1,
    // which never reach a byte that is still to be read
    int16_t* out = stream->buffers[bufferIndex];
    uint8_t* raw = (uint8_t*) out + STREAM_DECODE_SAMPLES;
    fseek(psp->soundsFile, (long) stream->fileOffset, SEEK_SET);
    size_t bytesRead = fread(raw, 1, toRead, psp->soundsFile);
    stream->fileOffset += (uint32_t) bytesRead;
    repeat(bytesRead, i) out[i] = MULAW_TABLE[raw[i]];
    stream->bufferSampleCount[bufferIndex] = (uint32_t) bytesRead;

    if (stream->fileOffset >= stream->fileEndOffset) {
        stream->endOfTrack = true;
    }
}

// Reset a stream to the beginning of its track (for looping)
static void streamResetToStart(PspAudioSystem* psp, PspMusicStream* stream) {
    stream->fileOffset = stream->fileStartOffset;
    stream->decoderPredictor = 0;
    stream->decoderStepIndex = 0;
    stream->endOfTrack = false;
    stream->readPosition = 0;
    stream->readPositionFrac = 0;

    // Fill both buffers from the start
    streamFillBuffer(psp, stream, 0);
    streamFillBuffer(psp, stream, 1);
    stream->activeBuffer = 0;
    stream->needsRefill = false;
}

// ===[ SFX Instance Helpers ]===

static PspSoundInstance* findFreeSlot(PspAudioSystem* psp) {
    // First pass: find an inactive slot
    repeat(MAX_PSP_SOUND_INSTANCES, i) {
        if (!psp->instances[i].active) {
            return &psp->instances[i];
        }
    }

    // Second pass: evict the lowest-priority ended sound
    PspSoundInstance* best = nullptr;
    repeat(MAX_PSP_SOUND_INSTANCES, i) {
        PspSoundInstance* inst = &psp->instances[i];
        if (inst->positionInt >= inst->totalSamples && !inst->loop) {
            if (best == nullptr || best->priority > inst->priority) {
                best = inst;
            }
        }
    }

    if (best != nullptr) {
        best->active = false;
    }

    return best;
}

static PspSoundInstance* findSfxInstanceById(PspAudioSystem* psp, int32_t instanceId) {
    for (int32_t i = 0; i < MAX_PSP_SOUND_INSTANCES; i++) {
        PspSoundInstance* inst = &psp->instances[i];
        if (inst->active && inst->instanceId == instanceId)
            return inst;
    }
    return nullptr;
}

// Find a music stream by instance ID
static PspMusicStream* findMusicStreamById(PspAudioSystem* psp, int32_t instanceId) {
    repeat(MAX_MUSIC_STREAMS, i) {
        if (psp->musicStreams[i].active && psp->musicStreams[i].instanceId == instanceId) {
            return &psp->musicStreams[i];
        }
    }
    return nullptr;
}

// Get the sample rate for a music stream (from AUDO or MUS entry)
static uint16_t getMusicStreamSampleRate(PspAudioSystem* psp, PspMusicStream* stream) {
    if (stream->soundIndex >= PSP_AUDIO_STREAM_INDEX_BASE) {
        int32_t musIndex = stream->soundIndex - PSP_AUDIO_STREAM_INDEX_BASE;
        if (psp->musEntryCount > musIndex) return psp->musEntries[musIndex].sampleRate;
        return PSP_AUDIO_OUTPUT_FREQ;
    }
    if ((uint16_t) stream->audoIndex < psp->audoEntryCount) return psp->audoEntries[stream->audoIndex].sampleRate;
    return PSP_AUDIO_OUTPUT_FREQ;
}

// ===[ Software Mixer ]===

static float spatialGain(const AudioSystem* audio, bool spatial, float x, float y, float z, float ref, float max, float factor) {
    if (!spatial || factor <= 0) return 1.0f;
    float dx = x - audio->listenerX;
    float dy = y - audio->listenerY;
    float dz = z - audio->listenerZ;
    float distance = sqrtf(dx * dx + dy * dy + dz * dz);
    if (distance > max) distance = max;
    if (distance <= ref) return 1.0f;
    float denominator = ref + factor * (distance - ref);
    return denominator > 0 ? ref / denominator : 1.0f;
}

static void mixAudio(PspAudioSystem* psp, int16_t* outBuf, int32_t samplePairs) {
    int32_t* accum = psp->mixAccum;
    memset(accum, 0, samplePairs * sizeof(int32_t));

    // ===[ Mix SFX instances (from LRU cache) ]===
    repeat(MAX_PSP_SOUND_INSTANCES, i) {
        PspSoundInstance* inst = &psp->instances[i];
        if (!inst->active || inst->paused) continue;

        DecodedPcmEntry* cache = cacheGet(psp, inst->audoIndex);
        if (cache == nullptr) continue;

        if (inst->positionInt >= inst->totalSamples) {
            if (inst->loop) {
                inst->positionInt = 0;
                inst->positionFrac = 0;
            } else {
                inst->active = false;
                continue;
            }
        }

        // Hoist per-instance constants out of the per-sample loop
        const uint8_t* pcm = cache->pcmData;
        uint32_t totalSamples = inst->totalSamples;
        bool loop = inst->loop;
        float gain = inst->currentGain * inst->sondVolume * psp->masterGain *
            spatialGain(&psp->base, inst->spatial, inst->spatialX, inst->spatialY, inst->spatialZ,
                        inst->falloffRef, inst->falloffMax, inst->falloffFactor) *
            AudioSystem_soundGroupGain(&psp->base, inst->soundIndex);
        int32_t gainQ15 = (int32_t) (gain * 32768.0f);
        PspAudoEntry* audo = &psp->audoEntries[inst->audoIndex];
        float stepRate = inst->pitch * inst->sondPitch * ((float) audo->sampleRate / (float) PSP_AUDIO_OUTPUT_FREQ);
        uint32_t stepInt = (uint32_t) stepRate;
        uint32_t stepFrac = (uint32_t) ((stepRate - (float) stepInt) * 4294967296.0f);
        bool nativeRate = (stepInt == 1 && stepFrac == 0);

        uint32_t posInt = inst->positionInt;
        uint32_t posFrac = inst->positionFrac;
        bool ended = false;

        if (nativeRate) {
            // Fast path: no resampling, no fractional position (most SFX at 22050 Hz)
            for (int32_t s = 0; samplePairs > s; s++) {
                int32_t sample = MULAW_TABLE[pcm[posInt]];
                accum[s] += (sample * gainQ15) >> 15;
                posInt++;

                if (posInt >= totalSamples) {
                    if (loop) {
                        posInt = 0;
                    } else {
                        ended = true;
                        break;
                    }
                }
            }
        } else {
            // Resampling path: linear interpolation with 32.32 fixed-point position
            for (int32_t s = 0; samplePairs > s; s++) {
                int32_t idx0 = (int32_t) posInt;
                int32_t idx1 = idx0 + 1;
                if ((uint32_t) idx1 >= totalSamples) idx1 = idx0;

                int32_t s0 = MULAW_TABLE[pcm[idx0]];
                int32_t s1 = MULAW_TABLE[pcm[idx1]];
                int32_t frac = (int32_t) (posFrac >> 16);
                int32_t sample = s0 + ((s1 - s0) * frac >> 16);

                accum[s] += (sample * gainQ15) >> 15;

                uint32_t oldFrac = posFrac;
                posFrac += stepFrac;
                if (oldFrac > posFrac) posInt++;
                posInt += stepInt;

                if (posInt >= totalSamples) {
                    if (loop) {
                        posInt = posInt % totalSamples;
                        posFrac = 0;
                    } else {
                        ended = true;
                        break;
                    }
                }
            }
        }

        inst->positionInt = posInt;
        inst->positionFrac = posFrac;
        if (ended) inst->active = false;
    }

    // ===[ Mix streaming music instances ]===
    repeat(MAX_MUSIC_STREAMS, i) {
        PspMusicStream* stream = &psp->musicStreams[i];
        if (!stream->active || stream->paused) continue;

        // Hoist per-stream constants (pitch/sampleRate don't change mid-mix)
        float gain = stream->currentGain * stream->sondVolume * psp->masterGain *
            spatialGain(&psp->base, stream->spatial, stream->spatialX, stream->spatialY, stream->spatialZ,
                        stream->falloffRef, stream->falloffMax, stream->falloffFactor) *
            AudioSystem_soundGroupGain(&psp->base, stream->soundIndex);
        int32_t gainQ15 = (int32_t) (gain * 32768.0f);
        uint16_t streamSampleRate = getMusicStreamSampleRate(psp, stream);
        float stepRate = stream->pitch * stream->sondPitch * ((float) streamSampleRate / (float) PSP_AUDIO_OUTPUT_FREQ);
        uint32_t stepInt = (uint32_t) stepRate;
        uint32_t stepFrac = (uint32_t) ((stepRate - (float) stepInt) * 4294967296.0f);
        bool nativeRate = (stepInt == 1 && stepFrac == 0);

        for (int32_t s = 0; samplePairs > s; s++) {
            uint32_t bufSamples = stream->bufferSampleCount[stream->activeBuffer];

            // Check if we've exhausted the active buffer
            if (stream->readPosition >= bufSamples) {
                if (stream->needsRefill && stream->endOfTrack) {
                    if (stream->loop) {
                        streamResetToStart(psp, stream);
                        bufSamples = stream->bufferSampleCount[stream->activeBuffer];
                        if (bufSamples == 0) break; // nothing could be read (e.g. while the console goes to sleep)
                    } else {
                        stream->active = false;
                        break;
                    }
                } else {
                    // Swap to the back buffer (which should have been refilled)
                    stream->activeBuffer ^= 1;
                    stream->readPosition = 0;
                    stream->readPositionFrac = 0;
                    stream->needsRefill = true;
                    bufSamples = stream->bufferSampleCount[stream->activeBuffer];

                    if (bufSamples == 0) {
                        if (stream->loop) {
                            streamResetToStart(psp, stream);
                            bufSamples = stream->bufferSampleCount[stream->activeBuffer];
                            if (bufSamples == 0) break; // nothing could be read (e.g. while the console goes to sleep)
                        } else {
                            stream->active = false;
                            break;
                        }
                    }
                }
            }

            int16_t* buf = stream->buffers[stream->activeBuffer];
            int32_t sample;

            if (nativeRate) {
                sample = buf[stream->readPosition];
            } else {
                int32_t idx0 = (int32_t) stream->readPosition;
                int32_t idx1 = idx0 + 1;
                if ((uint32_t) idx1 >= bufSamples) idx1 = idx0;

                int32_t s0 = buf[idx0];
                int32_t s1 = buf[idx1];
                int32_t frac = (int32_t) (stream->readPositionFrac >> 16);
                sample = s0 + ((s1 - s0) * frac >> 16);
            }

            accum[s] += (sample * gainQ15) >> 15;

            uint32_t oldFrac = stream->readPositionFrac;
            stream->readPositionFrac += stepFrac;
            if (oldFrac > stream->readPositionFrac) stream->readPosition++;
            stream->readPosition += stepInt;
        }
    }

    // ===[ Clamp mono accumulator and duplicate into interleaved stereo ]===
    for (int32_t s = 0; samplePairs > s; s++) {
        int32_t v = accum[s];
        if (v > 32767) v = 32767;
        if (-32768 > v) v = -32768;
        int16_t v16 = (int16_t) v;
        outBuf[s * 2]     = v16;
        outBuf[s * 2 + 1] = v16;
    }
}

// ===[ Mixer Thread ]===

// Mixes MIX_BUFFER_SAMPLES at a time and blocks on the SRC channel until the previous buffer has been played
static int mixerThread(MAYBE_UNUSED SceSize args, void* argp) {
    pspFpuMakeSafe();
    PspAudioSystem* psp = *(PspAudioSystem**) argp;
    int current = 0;
    while (psp->threadRunning) {
        int16_t* buffer = psp->outputBuffers[current];
        lockAudio(psp);
        mixAudio(psp, buffer, MIX_BUFFER_SAMPLES);
        unlockAudio(psp);
        sceAudioSRCOutputBlocking(PSP_AUDIO_VOLUME_MAX, buffer);
        current ^= 1;
    }
    return 0;
}

// ===[ Vtable Implementations ]===

static void pspInit(AudioSystem* audio, MAYBE_UNUSED DataWin* dataWin, MAYBE_UNUSED FileSystem* fileSystem) {
    PspAudioSystem* psp = (PspAudioSystem*) audio;
    audio->dw = dataWin;

    // Parse sound bank index
    parseSoundBank(psp);
    if (psp->sondEntries == nullptr || psp->audoEntries == nullptr) {
        logWarn("PSPAudioSystem: Failed to parse SOUNDBNK.BIN, audio disabled\n");
        return;
    }

    // Open SOUNDS.BIN for streaming (kept open for on-demand reads)
    openSoundsBin(psp);
    if (psp->soundsFile == nullptr) {
        logWarn("PSPAudioSystem: Failed to open SOUNDS.BIN, audio disabled\n");
        return;
    }

    // Initialize LRU cache (all slots empty)
    for (int i = 0; LRU_CACHE_SIZE > i; i++) {
        psp->cacheEntries[i].audoIndex = -1;
        psp->cacheEntries[i].pcmData = nullptr;
    }

    // Initialize sound instances
    memset(psp->instances, 0, sizeof(psp->instances));
    memset(psp->musicStreams, 0, sizeof(psp->musicStreams));
    psp->nextInstanceCounter = 0;
    psp->masterGain = 1.0f;

    buildMulawTable();

    int ret = sceKernelCreateLwMutex(&psp->lwMutex, "audio_mutex", 0x200 /* recursive */, 0, nullptr);
    if (ret < 0) {
        logWarn("PSPAudioSystem: sceKernelCreateLwMutex failed (0x%08X)\n", ret);
        return;
    }
    psp->mutex = 0;

    ret = sceAudioSRCChReserve(MIX_BUFFER_SAMPLES, PSP_AUDIO_OUTPUT_FREQ, 2);
    if (ret < 0) {
        logWarn("PSPAudioSystem: sceAudioSRCChReserve failed (0x%08X)\n", ret);
        return;
    }

    psp->initialized = true;
    psp->threadRunning = true;
    psp->thread = sceKernelCreateThread("audio_mixer", mixerThread, 0x12, 0x4000, PSP_THREAD_ATTR_USER, nullptr);
    if (psp->thread < 0) {
        logWarn("PSPAudioSystem: Could not create the mixer thread (0x%08X)\n", psp->thread);
        psp->initialized = false;
        sceAudioSRCChRelease();
        return;
    }
    PspAudioSystem* self = psp;
    sceKernelStartThread(psp->thread, sizeof(self), &self);
    logInfo("PSPAudioSystem: Initialized (output: %d Hz, 16-bit, stereo)\n", PSP_AUDIO_OUTPUT_FREQ);
}

static void pspDestroy(AudioSystem* audio) {
    Fmod_audioDestroy(audio);
    PspAudioSystem* psp = (PspAudioSystem*) audio;
    free(audio->groupGains);

    if (psp->initialized) {
        psp->threadRunning = false;
        sceKernelWaitThreadEnd(psp->thread, nullptr);
        sceKernelDeleteThread(psp->thread);
        sceAudioSRCChRelease();
    }
    if (psp->mutex >= 0) sceKernelDeleteLwMutex(&psp->lwMutex);

    // Close SOUNDS.BIN file handle
    if (psp->soundsFile != nullptr) {
        fclose(psp->soundsFile);
    }

    // Free all cached PCM data
    for (int i = 0; LRU_CACHE_SIZE > i; i++) {
        free(psp->cacheEntries[i].pcmData);
    }

    // Free sound bank entries
    free(psp->sondEntries);
    free(psp->audoEntries);

    // Free MUS entry names
    repeat(psp->musEntryCount, i) {
        free(psp->musEntries[i].name);
    }
    free(psp->musEntries);

    free(psp->baseDir);
    free(psp);
}

static void pspUpdate(AudioSystem* audio, float deltaTime) {
    PspAudioSystem* psp = (PspAudioSystem*) audio;
    if (!psp->initialized) return;

    // Cap deltaTime to prevent large fades on lag spikes
    if (deltaTime > 0.1f) deltaTime = 0.1f;
    AudioSystem_updateGroupGains(audio, deltaTime);

    // Update gain fading on SFX instances
    repeat(MAX_PSP_SOUND_INSTANCES, i) {
        PspSoundInstance* inst = &psp->instances[i];
        if (!inst->active) continue;

        if (inst->fadeTimeRemaining > 0.0f) {
            inst->fadeTimeRemaining -= deltaTime;
            if (0.0f >= inst->fadeTimeRemaining) {
                inst->fadeTimeRemaining = 0.0f;
                inst->currentGain = inst->targetGain;
            } else {
                float t = 1.0f - (inst->fadeTimeRemaining / inst->fadeTotalTime);
                inst->currentGain = inst->startGain + (inst->targetGain - inst->startGain) * t;
            }
        }
    }

    // Update gain fading on music streams
    repeat(MAX_MUSIC_STREAMS, i) {
        PspMusicStream* stream = &psp->musicStreams[i];
        if (!stream->active) continue;

        if (stream->fadeTimeRemaining > 0.0f) {
            stream->fadeTimeRemaining -= deltaTime;
            if (0.0f >= stream->fadeTimeRemaining) {
                stream->fadeTimeRemaining = 0.0f;
                stream->currentGain = stream->targetGain;
            } else {
                float t = 1.0f - (stream->fadeTimeRemaining / stream->fadeTotalTime);
                stream->currentGain = stream->startGain + (stream->targetGain - stream->startGain) * t;
            }
        }
    }

    // Refill music stream back buffers (do disc I/O here, outside the mixer loop)
    repeat(MAX_MUSIC_STREAMS, i) {
        PspMusicStream* stream = &psp->musicStreams[i];
        if (!stream->active || !stream->needsRefill) continue;
        // logInfo("PSPAudioSystem: Filling music stream %d back buffers...\n", stream->soundIndex);

        int backBuffer = stream->activeBuffer ^ 1;
        streamFillBuffer(psp, stream, backBuffer);
        stream->needsRefill = false;
    }


    // logInfo("PSPAudioSystem: Finished ticking the audio system\n");
}

static int32_t pspPlaySound(AudioSystem* audio, int32_t soundIndex, int32_t priority, bool loop) {
    // logInfo("PSPAudioSystem: Attempting to play sound index %d with priority %d, should loop? %d\n", soundIndex, priority, loop);
    PspAudioSystem* psp = (PspAudioSystem*) audio;
    if (!psp->initialized) return -1;

    // Check if this is a MUS stream index (created by audio_create_stream)
    if (soundIndex >= PSP_AUDIO_STREAM_INDEX_BASE) {
        int32_t musIndex = soundIndex - PSP_AUDIO_STREAM_INDEX_BASE;
        if (musIndex >= psp->musEntryCount) return -1;

        PspMusEntry* mus = &psp->musEntries[musIndex];

        // Find a free music stream slot
        PspMusicStream* stream = nullptr;
        repeat(MAX_MUSIC_STREAMS, i) {
            if (!psp->musicStreams[i].active) {
                stream = &psp->musicStreams[i];
                break;
            }
        }

        if (stream == nullptr) {
            return -1;
        }

        int32_t instanceId = PSP_SOUND_INSTANCE_ID_BASE + psp->nextInstanceCounter++;

        memset(stream, 0, sizeof(PspMusicStream));
        stream->active = true;
        stream->soundIndex = soundIndex;
        stream->audoIndex = -1;
        stream->instanceId = instanceId;
        stream->priority = priority;
        stream->loop = loop;
        stream->paused = false;
        stream->currentGain = 1.0f;
        stream->targetGain = 1.0f;
        stream->startGain = 1.0f;
        stream->sondVolume = 1.0f;
        stream->pitch = 1.0f;
        stream->sondPitch = 1.0f;

        stream->fileStartOffset = mus->dataOffset;
        stream->fileEndOffset = mus->dataOffset + mus->dataSize;
        stream->fileOffset = mus->dataOffset;
        stream->decoderPredictor = 0;
        stream->decoderStepIndex = 0;
        stream->endOfTrack = false;

        streamFillBuffer(psp, stream, 0);
        streamFillBuffer(psp, stream, 1);
        stream->activeBuffer = 0;
        stream->readPosition = 0;
        stream->needsRefill = false;

        logInfo("PSPAudioSystem: Streaming MUS '%s', size=%" PRIu32 " bytes, instanceId=%" PRId32 "\n", mus->name, mus->dataSize, instanceId);

        return instanceId;
    }

    if (0 > soundIndex || (uint16_t) soundIndex >= psp->sondEntryCount) {
        // logWarn("PSPAudioSystem: Invalid sound index %" PRId32 "\n", soundIndex);
        return -1;
    }

    PspSondEntry* sond = &psp->sondEntries[soundIndex];

    // 0xFFFF = unmapped sound (no audio data)
    if (sond->audoIndex == 0xFFFF) {
        return -1;
    }

    if (sond->audoIndex >= psp->audoEntryCount) {
        // logWarn("PSPAudioSystem: Invalid audo index %d for sound %" PRId32 "\n", sond->audoIndex, soundIndex);
        return -1;
    }

    // SOND volume and pitch are fixed-point * 256
    // A pitch of 0 means "default" (1.0) in GameMaker
    float sondVolume = (float) sond->volume / 256.0f;
    float sondPitch = (sond->pitch == 0) ? 1.0f : (float) sond->pitch / 256.0f;

    bool isEmbedded = (sond->flags & AUDIO_ENTRY_FLAG_IS_EMBEDDED) != 0;
    bool isCompressed = (sond->flags & AUDIO_ENTRY_FLAG_IS_COMPRESSED) != 0;

    // Some sounds are mis-flagged as embedded when they are actually long tracks (example: "spamton_neo_mix_ex_wip" in DELTARUNE Chapter 2)
    // Decoding them into the LRU cache would blow EE RAM, so force them through the streaming path when the decoded PCM would exceed the cache budget.
    PspAudoEntry* audoForSize = &psp->audoEntries[sond->audoIndex];
    uint32_t decodedPcmBytes = audoForSize->dataSize;
    if ((isEmbedded || isCompressed) && decodedPcmBytes > PSP_SFX_CACHE_MAX_BYTES) {
        logWarn("PSPAudioSystem: Sound %" PRId32 " (audo %d) would need %" PRIu32 " bytes of PCM in the cache! isEmbedded? %s; isCompressed? %s; Streaming instead...\n", soundIndex, sond->audoIndex, decodedPcmBytes, isEmbedded ? "true" : "false", isCompressed ? "true" : "false");
        isEmbedded = false;
        isCompressed = false;
    }

    if (!isEmbedded && !isCompressed) {
        // ===[ Streaming music path ]===
        // Find a free music stream slot
        PspMusicStream* stream = nullptr;
        repeat(MAX_MUSIC_STREAMS, i) {
            if (!psp->musicStreams[i].active) {
                stream = &psp->musicStreams[i];
                break;
            }
        }

        if (stream == nullptr) {
            // logWarn("PSPAudioSystem: No free music stream slots for sound %" PRId32 "\n", soundIndex);
            return -1;
        }

        PspAudoEntry* audo = &psp->audoEntries[sond->audoIndex];

        // Unique IDs prevent a stopped emitter voice from referring to a reused stream slot.
        int32_t instanceId = PSP_SOUND_INSTANCE_ID_BASE + psp->nextInstanceCounter++;

        memset(stream, 0, sizeof(PspMusicStream));
        stream->active = true;
        stream->soundIndex = soundIndex;
        stream->audoIndex = sond->audoIndex;
        stream->instanceId = instanceId;
        stream->priority = priority;
        stream->loop = loop;
        stream->paused = false;
        stream->currentGain = sondVolume;
        stream->targetGain = sondVolume;
        stream->startGain = sondVolume;
        stream->sondVolume = sondVolume;
        stream->pitch = 1.0f;
        stream->sondPitch = sondPitch;

        // Set up file streaming state
        stream->fileStartOffset = audo->dataOffset;
        stream->fileEndOffset = audo->dataOffset + audo->dataSize;
        stream->fileOffset = audo->dataOffset;
        stream->decoderPredictor = 0;
        stream->decoderStepIndex = 0;
        stream->endOfTrack = false;

        // Fill both buffers initially
        streamFillBuffer(psp, stream, 0);
        streamFillBuffer(psp, stream, 1);
        stream->activeBuffer = 0;
        stream->readPosition = 0;
        stream->needsRefill = false;

        logInfo("PSPAudioSystem: Streaming music soundIndex=%" PRId32 " audoIndex=%d, size=%" PRIu32 " bytes, instanceId=%" PRId32 "\n", soundIndex, sond->audoIndex, audo->dataSize, instanceId);

        return instanceId;
    }

    // ===[ Cached SFX path ]===
    // Ensure decoded PCM is in cache
    DecodedPcmEntry* cached = cacheGet(psp, sond->audoIndex);
    if (cached == nullptr) {
        cached = cacheInsert(psp, sond->audoIndex);
        if (cached == nullptr) {
            // logWarn("PSPAudioSystem: Failed to cache decoded audio for sound %" PRId32 "\n", soundIndex);
            return -1;
        }
    }

    // Find a free SFX instance slot
    PspSoundInstance* slot = findFreeSlot(psp);
    if (slot == nullptr) {
        // logWarn("PSPAudioSystem: No free sound slots for sound %" PRId32 "\n", soundIndex);
        return -1;
    }

    slot->spatial = false;
    slot->active = true;
    slot->soundIndex = soundIndex;
    slot->audoIndex = sond->audoIndex;
    slot->instanceId = PSP_SOUND_INSTANCE_ID_BASE + psp->nextInstanceCounter++;
    slot->priority = priority;
    slot->loop = loop;
    slot->paused = false;
    slot->positionInt = 0;
    slot->positionFrac = 0;
    slot->totalSamples = cached->pcmSampleCount;
    slot->pitch = 1.0f;
    slot->sondPitch = sondPitch;
    slot->currentGain = sondVolume;
    slot->targetGain = sondVolume;
    slot->startGain = sondVolume;
    slot->fadeTimeRemaining = 0.0f;
    slot->fadeTotalTime = 0.0f;
    slot->sondVolume = sondVolume;

    psp->nextInstanceCounter++;

    return slot->instanceId;
}

// ===[ Helper: Apply action to SFX instance, music stream, or all matching by soundIndex ]===
// These helpers handle the dual SFX/music lookup needed by stop/pause/resume/gain/pitch/etc.

// Find either a SFX instance or music stream by instanceId or soundIndex
// For instanceId lookups (>= PSP_SOUND_INSTANCE_ID_BASE), returns at most one match.
// For soundIndex lookups, iterates all matches via callback.

typedef void (*InstanceAction)(PspSoundInstance* sfx, PspMusicStream* music, void* userData);

static void forEachInstance(PspAudioSystem* psp, int32_t soundOrInstance, InstanceAction action, void* userData) {
    if (soundOrInstance >= PSP_AUDIO_STREAM_INDEX_BASE) {
        // MUS stream resource index: match by soundIndex on music streams
        repeat(MAX_MUSIC_STREAMS, i) {
            if (psp->musicStreams[i].active && psp->musicStreams[i].soundIndex == soundOrInstance) {
                action(nullptr, &psp->musicStreams[i], userData);
            }
        }
    } else if (soundOrInstance >= PSP_SOUND_INSTANCE_ID_BASE) {
        // Lookup by instance ID
        PspSoundInstance* sfx = findSfxInstanceById(psp, soundOrInstance);
        if (sfx != nullptr) {
            action(sfx, nullptr, userData);
            return;
        }
        PspMusicStream* music = findMusicStreamById(psp, soundOrInstance);
        if (music != nullptr) {
            action(nullptr, music, userData);
            return;
        }
    } else {
        // Lookup by sound index -- apply to all matching
        repeat(MAX_PSP_SOUND_INSTANCES, i) {
            if (psp->instances[i].active && psp->instances[i].soundIndex == soundOrInstance) {
                action(&psp->instances[i], nullptr, userData);
            }
        }
        repeat(MAX_MUSIC_STREAMS, i) {
            if (psp->musicStreams[i].active && psp->musicStreams[i].soundIndex == soundOrInstance) {
                action(nullptr, &psp->musicStreams[i], userData);
            }
        }
    }
}

static void actionStop(PspSoundInstance* sfx, PspMusicStream* music, MAYBE_UNUSED void* userData) {
    if (sfx != nullptr) sfx->active = false;
    if (music != nullptr) music->active = false;
}

static void actionPause(PspSoundInstance* sfx, PspMusicStream* music, MAYBE_UNUSED void* userData) {
    if (sfx != nullptr) sfx->paused = true;
    if (music != nullptr) music->paused = true;
}

static void actionResume(PspSoundInstance* sfx, PspMusicStream* music, MAYBE_UNUSED void* userData) {
    if (sfx != nullptr) sfx->paused = false;
    if (music != nullptr) music->paused = false;
}

typedef struct {
    float gain;
    uint32_t timeMs;
} GainParams;

static void actionSetGain(PspSoundInstance* sfx, PspMusicStream* music, void* userData) {
    GainParams* params = (GainParams*) userData;
    float gain = params->gain;
    uint32_t timeMs = params->timeMs;

    if (sfx != nullptr) {
        if (timeMs == 0) {
            sfx->currentGain = gain;
            sfx->targetGain = gain;
            sfx->fadeTimeRemaining = 0.0f;
        } else {
            sfx->startGain = sfx->currentGain;
            sfx->targetGain = gain;
            sfx->fadeTotalTime = (float) timeMs / 1000.0f;
            sfx->fadeTimeRemaining = sfx->fadeTotalTime;
        }
    }
    if (music != nullptr) {
        if (timeMs == 0) {
            music->currentGain = gain;
            music->targetGain = gain;
            music->fadeTimeRemaining = 0.0f;
        } else {
            music->startGain = music->currentGain;
            music->targetGain = gain;
            music->fadeTotalTime = (float) timeMs / 1000.0f;
            music->fadeTimeRemaining = music->fadeTotalTime;
        }
    }
}

static void actionSetPitch(PspSoundInstance* sfx, PspMusicStream* music, void* userData) {
    float pitch = *(float*) userData;
    if (sfx != nullptr) sfx->pitch = pitch;
    if (music != nullptr) music->pitch = pitch;
}

// ===[ Vtable: Stop/Pause/Resume/Gain/Pitch ]===

static void pspStopSound(AudioSystem* audio, int32_t soundOrInstance) {
    // logInfo("PSPAudioSystem: Stopping sound %d\n", soundOrInstance);
    forEachInstance((PspAudioSystem*) audio, soundOrInstance, actionStop, nullptr);
}

static void pspSetSoundSpatial(AudioSystem* audio, int32_t instanceId, float x, float y, float z, float vx, float vy, float vz, float ref, float max, float factor) {
    PspAudioSystem* psp = (PspAudioSystem*)audio;
    PspSoundInstance* sfx = findSfxInstanceById(psp, instanceId);
    PspMusicStream* music = findMusicStreamById(psp, instanceId);
    if (sfx != nullptr) {
        sfx->spatial = true;
        sfx->spatialX = x; sfx->spatialY = y; sfx->spatialZ = z;
        sfx->velocityX = vx; sfx->velocityY = vy; sfx->velocityZ = vz;
        sfx->falloffRef = ref > 0 ? ref : 0.0001f;
        sfx->falloffMax = max > 0 ? max : 0.0001f;
        sfx->falloffFactor = factor;
    }
    if (music != nullptr) {
        music->spatial = true;
        music->spatialX = x; music->spatialY = y; music->spatialZ = z;
        music->velocityX = vx; music->velocityY = vy; music->velocityZ = vz;
        music->falloffRef = ref > 0 ? ref : 0.0001f;
        music->falloffMax = max > 0 ? max : 0.0001f;
        music->falloffFactor = factor;
    }
}

static void pspSetListenerPosition(MAYBE_UNUSED AudioSystem* audio, MAYBE_UNUSED float x, MAYBE_UNUSED float y, MAYBE_UNUSED float z) {
    // The mixer reads the listener coordinates stored in AudioSystem.
}

static void pspStopAll(AudioSystem* audio) {
    // logInfo("PSPAudioSystem: Stopping all audios!\n");
    PspAudioSystem* psp = (PspAudioSystem*) audio;
    repeat(MAX_PSP_SOUND_INSTANCES, i) {
        psp->instances[i].active = false;
    }
    repeat(MAX_MUSIC_STREAMS, i) {
        psp->musicStreams[i].active = false;
    }
}

static bool pspIsPlaying(AudioSystem* audio, int32_t soundOrInstance) {
    PspAudioSystem* psp = (PspAudioSystem*) audio;

    if (soundOrInstance >= PSP_AUDIO_STREAM_INDEX_BASE) {
        // MUS stream resource index: match by soundIndex on music streams
        repeat(MAX_MUSIC_STREAMS, i) {
            PspMusicStream* stream = &psp->musicStreams[i];
            if (stream->active && stream->soundIndex == soundOrInstance && !stream->paused) return true;
        }
        return false;
    } else if (soundOrInstance >= PSP_SOUND_INSTANCE_ID_BASE) {
        PspSoundInstance* sfx = findSfxInstanceById(psp, soundOrInstance);
        if (sfx != nullptr) return !sfx->paused;
        PspMusicStream* music = findMusicStreamById(psp, soundOrInstance);
        if (music != nullptr) return !music->paused;
        return false;
    } else {
        repeat(MAX_PSP_SOUND_INSTANCES, i) {
            PspSoundInstance* inst = &psp->instances[i];
            if (inst->active && inst->soundIndex == soundOrInstance && !inst->paused) return true;
        }
        repeat(MAX_MUSIC_STREAMS, i) {
            PspMusicStream* stream = &psp->musicStreams[i];
            if (stream->active && stream->soundIndex == soundOrInstance && !stream->paused) return true;
        }
        return false;
    }
}

static void pspPauseSound(AudioSystem* audio, int32_t soundOrInstance) {
    // logInfo("PSPAudioSystem: Pausing sound %d\n", soundOrInstance);
    forEachInstance((PspAudioSystem*) audio, soundOrInstance, actionPause, nullptr);
}

static void pspResumeSound(AudioSystem* audio, int32_t soundOrInstance) {
    // logInfo("PSPAudioSystem: Resuming sound %d\n", soundOrInstance);
    forEachInstance((PspAudioSystem*) audio, soundOrInstance, actionResume, nullptr);
}

static void pspPauseAll(AudioSystem* audio) {
    // logInfo("PSPAudioSystem: Pausing all sounds!\n");
    PspAudioSystem* psp = (PspAudioSystem*) audio;
    repeat(MAX_PSP_SOUND_INSTANCES, i) {
        if (psp->instances[i].active) psp->instances[i].paused = true;
    }
    repeat(MAX_MUSIC_STREAMS, i) {
        if (psp->musicStreams[i].active) psp->musicStreams[i].paused = true;
    }
}

static void pspResumeAll(AudioSystem* audio) {
    // logInfo("PSPAudioSystem: Resuming all sounds!\n");
    PspAudioSystem* psp = (PspAudioSystem*) audio;
    repeat(MAX_PSP_SOUND_INSTANCES, i) {
        if (psp->instances[i].active) psp->instances[i].paused = false;
    }
    repeat(MAX_MUSIC_STREAMS, i) {
        if (psp->musicStreams[i].active) psp->musicStreams[i].paused = false;
    }
}

static void pspSetSoundGain(AudioSystem* audio, int32_t soundOrInstance, float gain, uint32_t timeMs) {
    GainParams params = { .gain = gain, .timeMs = timeMs };
    forEachInstance((PspAudioSystem*) audio, soundOrInstance, actionSetGain, &params);
}

static void pspSetGroupGain(AudioSystem* audio, int32_t groupIndex, float gain, uint32_t timeMs) {
    AudioSystem_setGroupGain(audio, groupIndex, gain, timeMs);
}

static float pspGetSoundGain(AudioSystem* audio, int32_t soundOrInstance) {
    PspAudioSystem* psp = (PspAudioSystem*) audio;
    if (soundOrInstance >= PSP_AUDIO_STREAM_INDEX_BASE) {
        repeat(MAX_MUSIC_STREAMS, i) {
            if (psp->musicStreams[i].active && psp->musicStreams[i].soundIndex == soundOrInstance) return psp->musicStreams[i].currentGain;
        }
    } else if (soundOrInstance >= PSP_SOUND_INSTANCE_ID_BASE) {
        PspSoundInstance* sfx = findSfxInstanceById(psp, soundOrInstance);
        if (sfx != nullptr) return sfx->currentGain;
        PspMusicStream* music = findMusicStreamById(psp, soundOrInstance);
        if (music != nullptr) return music->currentGain;
    } else {
        repeat(MAX_PSP_SOUND_INSTANCES, i) {
            if (psp->instances[i].active && psp->instances[i].soundIndex == soundOrInstance) return psp->instances[i].currentGain;
        }
        repeat(MAX_MUSIC_STREAMS, i) {
            if (psp->musicStreams[i].active && psp->musicStreams[i].soundIndex == soundOrInstance) return psp->musicStreams[i].currentGain;
        }
    }
    return 0.0f;
}

static void pspSetSoundPitch(AudioSystem* audio, int32_t soundOrInstance, float pitch) {
    // logInfo("PSPAudioSystem: Setting pitch of sound %d to %f\n", soundOrInstance, pitch);
    forEachInstance((PspAudioSystem*) audio, soundOrInstance, actionSetPitch, &pitch);
}

static float pspGetSoundPitch(AudioSystem* audio, int32_t soundOrInstance) {
    PspAudioSystem* psp = (PspAudioSystem*) audio;
    if (soundOrInstance >= PSP_AUDIO_STREAM_INDEX_BASE) {
        repeat(MAX_MUSIC_STREAMS, i) {
            if (psp->musicStreams[i].active && psp->musicStreams[i].soundIndex == soundOrInstance) return psp->musicStreams[i].pitch;
        }
    } else if (soundOrInstance >= PSP_SOUND_INSTANCE_ID_BASE) {
        PspSoundInstance* sfx = findSfxInstanceById(psp, soundOrInstance);
        if (sfx != nullptr) return sfx->pitch;
        PspMusicStream* music = findMusicStreamById(psp, soundOrInstance);
        if (music != nullptr) return music->pitch;
    } else {
        repeat(MAX_PSP_SOUND_INSTANCES, i) {
            if (psp->instances[i].active && psp->instances[i].soundIndex == soundOrInstance) return psp->instances[i].pitch;
        }
        repeat(MAX_MUSIC_STREAMS, i) {
            if (psp->musicStreams[i].active && psp->musicStreams[i].soundIndex == soundOrInstance) return psp->musicStreams[i].pitch;
        }
    }
    return 1.0f;
}

static float pspGetTrackPosition(AudioSystem* audio, int32_t soundOrInstance) {
    PspAudioSystem* psp = (PspAudioSystem*) audio;

    if (soundOrInstance >= PSP_AUDIO_STREAM_INDEX_BASE) {
        // MUS stream resource index
        repeat(MAX_MUSIC_STREAMS, i) {
            PspMusicStream* stream = &psp->musicStreams[i];
            if (stream->active && stream->soundIndex == soundOrInstance) {
                uint32_t bytesConsumed = stream->fileOffset - stream->fileStartOffset;
                uint32_t samplesConsumed = bytesConsumed;
                return (float) samplesConsumed / (float) getMusicStreamSampleRate(psp, stream);
            }
        }
    } else if (soundOrInstance >= PSP_SOUND_INSTANCE_ID_BASE) {
        PspSoundInstance* sfx = findSfxInstanceById(psp, soundOrInstance);
        if (sfx != nullptr && sfx->audoIndex < psp->audoEntryCount) {
            return (float) sfx->positionInt / (float) psp->audoEntries[sfx->audoIndex].sampleRate;
        }
        PspMusicStream* music = findMusicStreamById(psp, soundOrInstance);
        if (music != nullptr) {
            uint32_t bytesConsumed = music->fileOffset - music->fileStartOffset;
            uint32_t samplesConsumed = bytesConsumed;
            return (float) samplesConsumed / (float) getMusicStreamSampleRate(psp, music);
        }
    } else {
        repeat(MAX_PSP_SOUND_INSTANCES, i) {
            PspSoundInstance* inst = &psp->instances[i];
            if (inst->active && inst->soundIndex == soundOrInstance && inst->audoIndex < psp->audoEntryCount) {
                return (float) inst->positionInt / (float) psp->audoEntries[inst->audoIndex].sampleRate;
            }
        }
        repeat(MAX_MUSIC_STREAMS, i) {
            PspMusicStream* stream = &psp->musicStreams[i];
            if (stream->active && stream->soundIndex == soundOrInstance) {
                uint32_t bytesConsumed = stream->fileOffset - stream->fileStartOffset;
                uint32_t samplesConsumed = bytesConsumed;
                return (float) samplesConsumed / (float) getMusicStreamSampleRate(psp, stream);
            }
        }
    }
    return 0.0f;
}

// Seek a music stream to a position in seconds
static void seekMusicStream(PspAudioSystem* psp, PspMusicStream* music, float positionSeconds) {
    float sampleRate = (float) getMusicStreamSampleRate(psp, music);
    uint32_t targetSample = (uint32_t) (positionSeconds * sampleRate);
    // mu-law: one byte per sample
    uint32_t byteOffset = targetSample;
    uint32_t maxBytes = music->fileEndOffset - music->fileStartOffset;
    if (byteOffset > maxBytes) byteOffset = maxBytes;

    // Reset decoder state and seek
    music->fileOffset = music->fileStartOffset + byteOffset;
    music->decoderPredictor = 0;
    music->decoderStepIndex = 0;
    music->endOfTrack = false;
    music->readPosition = 0;

    // Re-fill both buffers from the new position
    streamFillBuffer(psp, music, 0);
    streamFillBuffer(psp, music, 1);
    music->activeBuffer = 0;
    music->needsRefill = false;
}

static void pspSetTrackPosition(AudioSystem* audio, int32_t soundOrInstance, float positionSeconds) {
    // logInfo("PSPAudioSystem: Setting track position of sound %d to %f\n", soundOrInstance, positionSeconds);
    PspAudioSystem* psp = (PspAudioSystem*) audio;

    if (soundOrInstance >= PSP_AUDIO_STREAM_INDEX_BASE) {
        // MUS stream resource index
        repeat(MAX_MUSIC_STREAMS, i) {
            PspMusicStream* stream = &psp->musicStreams[i];
            if (stream->active && stream->soundIndex == soundOrInstance) {
                seekMusicStream(psp, stream, positionSeconds);
                return;
            }
        }
    } else if (soundOrInstance >= PSP_SOUND_INSTANCE_ID_BASE) {
        // SFX track position
        PspSoundInstance* sfx = findSfxInstanceById(psp, soundOrInstance);
        if (sfx != nullptr && sfx->audoIndex < psp->audoEntryCount) {
            float sampleRate = (float) psp->audoEntries[sfx->audoIndex].sampleRate;
            sfx->positionInt = (uint32_t) (positionSeconds * sampleRate);
            sfx->positionFrac = 0;
            if (sfx->positionInt >= sfx->totalSamples) {
                sfx->positionInt = sfx->totalSamples > 0 ? sfx->totalSamples - 1 : 0;
            }
            return;
        }
        // Music stream seek: reset decoder and re-seek
        PspMusicStream* music = findMusicStreamById(psp, soundOrInstance);
        if (music != nullptr) {
            seekMusicStream(psp, music, positionSeconds);
        }
    } else {
        // By sound index (apply to first match)
        repeat(MAX_PSP_SOUND_INSTANCES, i) {
            PspSoundInstance* inst = &psp->instances[i];
            if (inst->active && inst->soundIndex == soundOrInstance && inst->audoIndex < psp->audoEntryCount) {
                float sampleRate = (float) psp->audoEntries[inst->audoIndex].sampleRate;
                inst->positionInt = (uint32_t) (positionSeconds * sampleRate);
                inst->positionFrac = 0;
                if (inst->positionInt >= inst->totalSamples) {
                    inst->positionInt = inst->totalSamples > 0 ? inst->totalSamples - 1 : 0;
                }
                return;
            }
        }
    }
}

// Total length of a sound in seconds. Looks up the AUDO or MUS entry's decoded sampleCount and divides by sampleRate.
static float pspGetSoundLength(AudioSystem* audio, int32_t soundOrInstance) {
    PspAudioSystem* psp = (PspAudioSystem*) audio;

    int32_t audoIndex = -1;
    int32_t musIndex = -1;

    if (soundOrInstance >= PSP_AUDIO_STREAM_INDEX_BASE) {
        musIndex = soundOrInstance - PSP_AUDIO_STREAM_INDEX_BASE;
    } else if (soundOrInstance >= PSP_SOUND_INSTANCE_ID_BASE) {
        PspSoundInstance* sfx = findSfxInstanceById(psp, soundOrInstance);
        if (sfx != nullptr) {
            audoIndex = sfx->audoIndex;
        } else {
            PspMusicStream* music = findMusicStreamById(psp, soundOrInstance);
            if (music != nullptr && music->soundIndex >= PSP_AUDIO_STREAM_INDEX_BASE) {
                musIndex = music->soundIndex - PSP_AUDIO_STREAM_INDEX_BASE;
            }
        }
    } else {
        // SOND resource index — map to AUDO via the SOND entry
        if (psp->sondEntryCount > (uint32_t) soundOrInstance) {
            uint16_t mapped = psp->sondEntries[soundOrInstance].audoIndex;
            if (mapped != 0xFFFF) audoIndex = mapped;
        }
    }

    if (psp->audoEntryCount > (uint32_t) audoIndex) {
        if (audoIndex >= 0) {
            PspAudoEntry* audo = &psp->audoEntries[audoIndex];
            if (audo->sampleRate == 0 || audo->sampleCount == 0) return 0.0f;
            return (float) audo->sampleCount / (float) audo->sampleRate;
        }
        if (musIndex >= 0) {
            PspMusEntry* mus = &psp->musEntries[musIndex];
            if (mus->sampleRate == 0 || mus->sampleCount == 0) return 0.0f;
            return (float) mus->sampleCount / (float) mus->sampleRate;
        }
    }
    return 0.0f;
}

static void pspSetMasterGain(AudioSystem* audio, float gain) {
    // logInfo("PSPAudioSystem: Setting master gain to %f\n", gain);
    PspAudioSystem* psp = (PspAudioSystem*) audio;
    psp->masterGain = gain;
}

static void pspSetMasterGainForListener(AudioSystem* audio, float gain, int32_t id) {
    if (id != 0) return;
    PspAudioSystem* psp = (PspAudioSystem*) audio;
    psp->masterGain = gain;
}

static void pspSetChannelCount(MAYBE_UNUSED AudioSystem* audio, MAYBE_UNUSED int32_t count) {
    // No-op: software mixer handles all channels internally
}

static void pspGroupLoad(MAYBE_UNUSED AudioSystem* audio, MAYBE_UNUSED int32_t groupIndex) {
    // No-op: all audio is available from SOUNDS.BIN
}

static bool pspGroupIsLoaded(MAYBE_UNUSED AudioSystem* audio, MAYBE_UNUSED int32_t groupIndex) {
    return true;
}

static int32_t pspCreateStream(AudioSystem* audio, const char* filename) {
    PspAudioSystem* psp = (PspAudioSystem*) audio;
    if (!psp->initialized) return -1;

    // Look up the filename in the MUS string table
    const char* base = strrchr(filename, '/');
    base = base != nullptr ? base + 1 : filename;
    for (int i = 0; psp->musEntryCount > i; i++) {
        if (strcasecmp(psp->musEntries[i].name, base) == 0) {
            int32_t streamIndex = PSP_AUDIO_STREAM_INDEX_BASE + i;
            logInfo("PSPAudioSystem: Created stream %" PRId32 " for '%s'\n", streamIndex, filename);
            return streamIndex;
        }
    }

    logWarn("PSPAudioSystem: audio_create_stream: '%s' not found in MUS entries\n", filename);
    return -1;
}

static bool pspDestroyStream(AudioSystem* audio, int32_t streamIndex) {
    PspAudioSystem* psp = (PspAudioSystem*) audio;

    // Stop all music streams that were playing this stream
    repeat(MAX_MUSIC_STREAMS, i) {
        if (psp->musicStreams[i].active && psp->musicStreams[i].soundIndex == streamIndex) {
            psp->musicStreams[i].active = false;
        }
    }

    return true;
}

// ===[ Vtable ]===

static AudioSystemVtable pspAudioSystemVtable;

// Every entry point runs under the mixer mutex (the lock is recursive, so wrappers may nest)
#define LOCKED_VOID(name, params, args) \
    static void name##Locked params { lockAudio((PspAudioSystem*) audio); name args; unlockAudio((PspAudioSystem*) audio); }
#define LOCKED_RET(type, name, params, args) \
    static type name##Locked params { lockAudio((PspAudioSystem*) audio); type r = name args; unlockAudio((PspAudioSystem*) audio); return r; }

LOCKED_VOID(pspUpdate, (AudioSystem* audio, float deltaTime), (audio, deltaTime))
LOCKED_RET(int32_t, pspPlaySound, (AudioSystem* audio, int32_t soundIndex, int32_t priority, bool loop), (audio, soundIndex, priority, loop))
LOCKED_VOID(pspSetSoundSpatial, (AudioSystem* audio, int32_t instanceId, float x, float y, float z, float vx, float vy, float vz, float ref, float max, float factor), (audio, instanceId, x, y, z, vx, vy, vz, ref, max, factor))
LOCKED_VOID(pspStopSound, (AudioSystem* audio, int32_t soundOrInstance), (audio, soundOrInstance))
LOCKED_VOID(pspStopAll, (AudioSystem* audio), (audio))
LOCKED_RET(bool, pspIsPlaying, (AudioSystem* audio, int32_t soundOrInstance), (audio, soundOrInstance))
LOCKED_VOID(pspPauseSound, (AudioSystem* audio, int32_t soundOrInstance), (audio, soundOrInstance))
LOCKED_VOID(pspResumeSound, (AudioSystem* audio, int32_t soundOrInstance), (audio, soundOrInstance))
LOCKED_VOID(pspPauseAll, (AudioSystem* audio), (audio))
LOCKED_VOID(pspResumeAll, (AudioSystem* audio), (audio))
LOCKED_VOID(pspSetSoundGain, (AudioSystem* audio, int32_t soundOrInstance, float gain, uint32_t timeMs), (audio, soundOrInstance, gain, timeMs))
LOCKED_RET(float, pspGetSoundGain, (AudioSystem* audio, int32_t soundOrInstance), (audio, soundOrInstance))
LOCKED_VOID(pspSetSoundPitch, (AudioSystem* audio, int32_t soundOrInstance, float pitch), (audio, soundOrInstance, pitch))
LOCKED_RET(float, pspGetSoundPitch, (AudioSystem* audio, int32_t soundOrInstance), (audio, soundOrInstance))
LOCKED_RET(float, pspGetTrackPosition, (AudioSystem* audio, int32_t soundOrInstance), (audio, soundOrInstance))
LOCKED_VOID(pspSetTrackPosition, (AudioSystem* audio, int32_t soundOrInstance, float positionSeconds), (audio, soundOrInstance, positionSeconds))
LOCKED_RET(float, pspGetSoundLength, (AudioSystem* audio, int32_t soundOrInstance), (audio, soundOrInstance))
LOCKED_VOID(pspSetMasterGain, (AudioSystem* audio, float gain), (audio, gain))
LOCKED_VOID(pspSetMasterGainForListener, (AudioSystem* audio, float gain, int32_t id), (audio, gain, id))
LOCKED_VOID(pspSetGroupGain, (AudioSystem* audio, int32_t groupIndex, float gain, uint32_t timeMs), (audio, groupIndex, gain, timeMs))
LOCKED_RET(int32_t, pspCreateStream, (AudioSystem* audio, const char* filename), (audio, filename))
LOCKED_RET(bool, pspDestroyStream, (AudioSystem* audio, int32_t streamIndex), (audio, streamIndex))

// ===[ Lifecycle ]===

PspAudioSystem* PspAudioSystem_create(const char* dataWinPath) {
    PspAudioSystem* psp = safeCalloc(1, sizeof(PspAudioSystem));
    psp->mutex = -1;
    // SOUNDBNK.BIN and SOUNDS.BIN live next to data.win
    const char* slash = strrchr(dataWinPath, '/');
    size_t dirLen = slash != nullptr ? (size_t) (slash - dataWinPath + 1) : 0;
    psp->baseDir = safeMalloc(dirLen + 1);
    memcpy(psp->baseDir, dataWinPath, dirLen);
    psp->baseDir[dirLen] = '\0';
    pspAudioSystemVtable.init = pspInit;
    pspAudioSystemVtable.destroy = pspDestroy;
    pspAudioSystemVtable.update = pspUpdateLocked;
    pspAudioSystemVtable.playSound = pspPlaySoundLocked;
    pspAudioSystemVtable.setSoundSpatial = pspSetSoundSpatialLocked;
    pspAudioSystemVtable.setListenerPosition = pspSetListenerPosition;
    pspAudioSystemVtable.stopSound = pspStopSoundLocked;
    pspAudioSystemVtable.stopAll = pspStopAllLocked;
    pspAudioSystemVtable.isPlaying = pspIsPlayingLocked;
    pspAudioSystemVtable.pauseSound = pspPauseSoundLocked;
    pspAudioSystemVtable.resumeSound = pspResumeSoundLocked;
    pspAudioSystemVtable.pauseAll = pspPauseAllLocked;
    pspAudioSystemVtable.resumeAll = pspResumeAllLocked;
    pspAudioSystemVtable.suspend = pspPauseAllLocked;
    pspAudioSystemVtable.resume = pspResumeAllLocked;
    pspAudioSystemVtable.setSoundGain = pspSetSoundGainLocked;
    pspAudioSystemVtable.getSoundGain = pspGetSoundGainLocked;
    pspAudioSystemVtable.setSoundPitch = pspSetSoundPitchLocked;
    pspAudioSystemVtable.getSoundPitch = pspGetSoundPitchLocked;
    pspAudioSystemVtable.getTrackPosition = pspGetTrackPositionLocked;
    pspAudioSystemVtable.setTrackPosition = pspSetTrackPositionLocked;
    pspAudioSystemVtable.getSoundLength = pspGetSoundLengthLocked;
    pspAudioSystemVtable.setMasterGain = pspSetMasterGainLocked;
    pspAudioSystemVtable.setMasterGainForListener = pspSetMasterGainForListenerLocked;
    pspAudioSystemVtable.setChannelCount = pspSetChannelCount;
    pspAudioSystemVtable.setGroupGain = pspSetGroupGainLocked;
    pspAudioSystemVtable.groupLoad = pspGroupLoad;
    pspAudioSystemVtable.groupIsLoaded = pspGroupIsLoaded;
    pspAudioSystemVtable.createStream = pspCreateStreamLocked;
    pspAudioSystemVtable.destroyStream = pspDestroyStreamLocked;
    psp->base.vtable = &pspAudioSystemVtable;
    psp->masterGain = 1.0f;
    return psp;
}
