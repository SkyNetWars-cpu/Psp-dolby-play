#include "Mp3Player.h"
#include <cstdio>
#include <cstring>
#include <cmath>
#include <cstdint>
#ifdef __PSP__
#include <pspkernel.h>
#include <pspiofilemgr.h>
#include <pspmp3.h>
#include <pspaudio.h>
#include <psputility.h>
#endif

namespace savage {
Mp3Player::Mp3Player() : opened_(false), paused_(false), sampleRate_(44100), channels_(2), elapsedSeconds_(0), samplesPlayed_(0)
#ifdef __PSP__
, fd_(-1), mp3Handle_(-1), audioFrames_(0)
#endif
{}
Mp3Player::~Mp3Player() { shutdown(); }
bool Mp3Player::initialize() {
#ifdef __PSP__
    int rc = sceUtilityLoadModule(PSP_MODULE_AV_AVCODEC);
    if (rc < 0 && rc != 0x80020139) { error_ = "Нет модуля аудиокодека"; return false; }
    rc = sceUtilityLoadModule(PSP_MODULE_AV_MP3);
    if (rc < 0 && rc != 0x80020139) { error_ = "Нет модуля MP3"; return false; }
    rc = sceMp3InitResource();
    if (rc < 0 && rc != 0x80671402) { error_ = "Ошибка инициализации MP3"; return false; }
#endif
    return true;
}
void Mp3Player::shutdown() { close();
#ifdef __PSP__
    sceMp3TermResource();
#endif
}
#ifdef __PSP__
bool Mp3Player::fillStream() {
    if (fd_ < 0 || mp3Handle_ < 0) return false;
    unsigned char* dst = 0; SceInt32 toWrite = 0, srcPos = 0;
    int rc = sceMp3GetInfoToAddStreamData(mp3Handle_, &dst, &toWrite, &srcPos);
    if (rc < 0 || !dst || toWrite <= 0) return false;
    if (sceIoLseek32(fd_, srcPos, SEEK_SET) < 0) return false;
    int got = sceIoRead(fd_, dst, toWrite);
    if (got <= 0) return false;
    return sceMp3NotifyAddStreamData(mp3Handle_, got) >= 0;
}
#endif
bool Mp3Player::open(const std::string& path, DspEngine& dsp) {
    close(); error_.clear(); elapsedSeconds_ = 0; samplesPlayed_ = 0;
#ifdef __PSP__
    fd_ = sceIoOpen(path.c_str(), PSP_O_RDONLY, 0777);
    if (fd_ < 0) { error_ = "Не удалось открыть MP3"; return false; }
    int end = sceIoLseek32(fd_, 0, SEEK_END);
    if (end <= 0) { error_ = "MP3 пустой или не читается"; close(); return false; }

    // sceMp3 expects the stream to begin at an MPEG audio frame, not at an
    // ID3v2 metadata header. Many tagged MP3 files otherwise fail sceMp3Init.
    int audioStart = 0;
    unsigned char id3[10];
    if (sceIoLseek32(fd_, 0, SEEK_SET) < 0) { error_ = "Не удалось перейти к аудиоданным MP3"; close(); return false; }
    int headerBytes = sceIoRead(fd_, id3, sizeof(id3));
    if (headerBytes == (int)sizeof(id3) && id3[0] == 'I' && id3[1] == 'D' && id3[2] == '3') {
        // ID3 sizes are 28-bit syncsafe integers. Reject malformed headers
        // instead of handing an arbitrary offset to the hardware decoder.
        if ((id3[6] | id3[7] | id3[8] | id3[9]) & 0x80) {
            error_ = "Повреждён тег ID3v2"; close(); return false;
        }
        uint32_t tagSize = (uint32_t(id3[6]) << 21) | (uint32_t(id3[7]) << 14) |
                           (uint32_t(id3[8]) << 7) | uint32_t(id3[9]);
        uint64_t start = 10u + (uint64_t)tagSize;
        // ID3v2.4 can place a 10-byte footer after the tag body.
        if (id3[3] == 4 && (id3[5] & 0x10)) start += 10u;
        if (start >= (uint64_t)end) {
            error_ = "В MP3 нет аудиоданных после ID3v2"; close(); return false;
        }
        audioStart = (int)start;
    } else if (headerBytes < 0) {
        error_ = "Не удалось прочитать заголовок MP3"; close(); return false;
    }

    // A trailing ID3v1 block is metadata, not part of the MPEG stream.
    int streamEnd = end;
    if (end >= 128 && sceIoLseek32(fd_, end - 128, SEEK_SET) >= 0) {
        unsigned char tail[3];
        if (sceIoRead(fd_, tail, sizeof(tail)) == (int)sizeof(tail) &&
            tail[0] == 'T' && tail[1] == 'A' && tail[2] == 'G') streamEnd -= 128;
    }
    if (streamEnd <= audioStart) { error_ = "В MP3 нет аудиоданных"; close(); return false; }

    SceMp3InitArg arg; std::memset(&arg, 0, sizeof(arg));
    arg.mp3StreamStart = audioStart; arg.mp3StreamEnd = streamEnd;
    arg.mp3Buf = mp3Buffer_; arg.mp3BufSize = sizeof(mp3Buffer_);
    arg.pcmBuf = pcmBuffer_; arg.pcmBufSize = sizeof(pcmBuffer_);
    mp3Handle_ = sceMp3ReserveMp3Handle(&arg);
    if (mp3Handle_ < 0) { error_ = "Не удалось запустить декодер MP3 PSP"; close(); return false; }
    if (!fillStream()) { error_ = "Не удалось подготовить поток MP3"; close(); return false; }
    int rc = sceMp3Init(mp3Handle_);
    if (rc < 0) { error_ = "Формат MP3 повреждён или не поддерживается"; close(); return false; }
    sampleRate_ = (uint32_t)sceMp3GetSamplingRate(mp3Handle_);
    channels_ = (uint32_t)sceMp3GetMp3ChannelNum(mp3Handle_);
    if (sampleRate_ < 8000 || sampleRate_ > 48000 || channels_ < 1 || channels_ > 2) {
        error_ = "Параметры MP3 не поддерживаются"; close(); return false;
    }
    dsp.configure(sampleRate_, dsp.settings());
    const float frequencies[12]={50,80,125,200,315,500,800,1250,2000,3200,5000,8000};
    const float pi=3.14159265358979323846f;
    for(unsigned i=0;i<12;++i) spectrumCoeff_[i]=2.0f*std::cos(2.0f*pi*frequencies[i]/(float)sampleRate_);
    spectrum_.fill(0.0f);
    opened_ = true; paused_ = false; return true;
#else
    (void)path; (void)dsp; error_ = "Воспроизведение доступно в версии для PSP"; return false;
#endif
}
void Mp3Player::close() {
#ifdef __PSP__
    if (mp3Handle_ >= 0) { sceMp3ReleaseMp3Handle(mp3Handle_); mp3Handle_ = -1; }
    if (fd_ >= 0) { sceIoClose(fd_); fd_ = -1; }
    if (audioFrames_ > 0) { sceAudioSRCChRelease(); audioFrames_ = 0; }
#endif
    opened_ = false; paused_ = false;
}
bool Mp3Player::seekRelative(int seconds, DspEngine& dsp) {
#ifdef __PSP__
    if(!opened_ || mp3Handle_<0) return false;
    int frameCount=sceMp3GetFrameNum(mp3Handle_);
    int samplesPerFrame=sceMp3GetMaxOutputSample(mp3Handle_);
    if(frameCount<=0 || samplesPerFrame<=0 || !sampleRate_) return false;
    int current=(int)elapsedSeconds_+seconds;
    int total=(int)(((uint64_t)frameCount*(unsigned)samplesPerFrame)/sampleRate_);
    if(current<0) current=0; if(current>total) current=total;
    unsigned target=(unsigned)(((uint64_t)current*sampleRate_)/(unsigned)samplesPerFrame);
    if(target>=(unsigned)frameCount) target=(unsigned)frameCount-1;
    if(sceMp3ResetPlayPositionByFrame(mp3Handle_,target)<0) return false;
    samplesPlayed_=(uint64_t)target*(unsigned)samplesPerFrame;
    elapsedSeconds_=(uint32_t)(samplesPlayed_/sampleRate_);
    dsp.reset();
    if(audioFrames_>0) { sceAudioSRCChRelease(); audioFrames_=0; }
    fillStream();
    return true;
#else
    (void)seconds; (void)dsp; return false;
#endif
}

bool Mp3Player::pump(DspEngine& dsp) {
    if (!opened_ || paused_) return opened_;
#ifdef __PSP__
    if (sceMp3CheckStreamDataNeeded(mp3Handle_) > 0) fillStream();
    short* decoded = 0;
    int bytes = sceMp3Decode(mp3Handle_, &decoded);
    if (bytes <= 0 || !decoded) { close(); return false; }
    const unsigned frames = (unsigned)bytes / (2u * channels_);
    if (!frames || frames > 1152) { error_ = "Ошибка размера блока декодера MP3"; close(); return false; }
    for (unsigned i=0;i<frames;++i) {
        float l = decoded[i*channels_] * (1.0f / 32768.0f);
        float r = channels_ == 2 ? decoded[i*2+1] * (1.0f / 32768.0f) : l;
        floatBuffer_[i] = {l,r};
    }
    // Twelve low-cost Goertzel bands feed the animated 24-column Now Playing meter.
    for(unsigned band=0;band<12;++band) {
        float s1=0.0f,s2=0.0f; const float coeff=spectrumCoeff_[band];
        for(unsigned i=0;i<frames;++i) { const float mono=0.5f*(floatBuffer_[i].l+floatBuffer_[i].r); const float s=mono+coeff*s1-s2; s2=s1; s1=s; }
        float power=s1*s1+s2*s2-coeff*s1*s2; if(power<0)power=0;
        float level=std::sqrt(power)/(float)frames; level=std::sqrt(level)*5.0f; if(level>32)level=32;
        spectrum_[band*2]=spectrum_[band*2]*0.62f+level*0.38f;
        spectrum_[band*2+1]=spectrum_[band*2+1]*0.62f+level*0.38f;
    }
    // DspEngine is deliberately block-bounded to keep the audio path predictable.
    for (unsigned offset=0; offset<frames; offset += DspEngine::kMaxBlockFrames)
        dsp.process(floatBuffer_ + offset, (frames-offset > DspEngine::kMaxBlockFrames) ? DspEngine::kMaxBlockFrames : frames-offset);
    for (unsigned i=0;i<frames;++i) {
        float l = floatBuffer_[i].l * 32767.0f, r = floatBuffer_[i].r * 32767.0f;
        if (l > 32767) l=32767; if (l < -32768) l=-32768;
        if (r > 32767) r=32767; if (r < -32768) r=-32768;
        stereoBuffer_[i*2] = (int16_t)l; stereoBuffer_[i*2+1] = (int16_t)r;
    }
    if (audioFrames_ != (int)frames) {
        if (audioFrames_ > 0) sceAudioSRCChRelease();
        if (sceAudioSRCChReserve((int)frames, (int)sampleRate_, 2) < 0) { error_ = "Не удалось запустить аудиовыход PSP"; close(); return false; }
        audioFrames_ = (int)frames;
    }
    if (sceAudioSRCOutputBlocking(PSP_AUDIO_VOLUME_MAX, stereoBuffer_) < 0) { error_ = "Ошибка аудиовыхода PSP"; close(); return false; }
    samplesPlayed_ += frames; elapsedSeconds_ = (uint32_t)(samplesPlayed_ / sampleRate_);
    if (sceMp3CheckStreamDataNeeded(mp3Handle_) > 0) fillStream();
    return true;
#else
    (void)dsp; return false;
#endif
}
}
