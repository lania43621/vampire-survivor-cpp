#include <iostream>
#include <vector>
#include <string>
#include <fstream>
#include <thread>
#include <mutex>
#include <atomic>
#include <cstdlib>
#include <ctime>
#include <cmath>
#include <cstring>
#include <algorithm>
#include <random>
#include <windows.h>
#include <mmsystem.h>
#include <gdiplus.h>

#pragma comment(lib, "Gdiplus.lib")
#pragma comment(lib, "winmm.lib")

using namespace std;
using namespace Gdiplus;

const int DEFAULT_WIN_W = 1024;
const int DEFAULT_WIN_H = 600;

const int MAP_W = 2048;
const int MAP_H = 1200;
const int MAX_SECONDS = 20 * 60;
const float PI_F = 3.14159265f;

const int SHEET_COLS = 5;
const int SHEET_ROWS = 4;

const int MAX_ENEMIES = 160;
const int MAX_PROJECTILES = 220;
const int MAX_ENEMY_PROJECTILES = 360;

const wchar_t* MAP_FILE = L"맵.png";
const wchar_t* MONSTER_FILE = L"몬스터.png";
const wchar_t* ASSETS_FILE = L"캐릭터_무기_보스.png";
const wchar_t* EFFECT_HEAL_FILE = L"이펙트_힐팩.png";
const wchar_t* HIDDEN_BOSS_FILE = L"히든_보스.png";
const wchar_t* PLAYER_WALK_FILE = L"걷는 니아.png";
const wchar_t* PLAYER_IDLE_FILE = L"선 니아.png";
const wchar_t* TITLE_ART_FILE = L"시작화면.png";

const wchar_t* BGM_NORMAL_WAV = L"기본 bgm.wav";
const wchar_t* BGM_BOSS_WAV = L"보스 bgm.wav";

enum WeaponType {
    WPN_METEOR = 0,
    WPN_SAW = 1,
    WPN_ROCKET = 2,
    WPN_ORB = 3
};

float clampFloat(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

struct PcmTrack {
    vector<int16_t> samples;
    int channels = 2;
    int sampleRate = 44100;
};

struct ActiveSfx {
    vector<int16_t> samples;
    size_t cursor = 0;
    float gain = 0.35f;
};

// Win32 waveOut 기반 BGM 루프 전환 + 합성 효과음(미사일/피격) 믹서
class AudioEngine {
public:
    void init() {
        if (running_.load()) return;

        bool okNormal = loadWavFile(BGM_NORMAL_WAV, normalBgm_);
        bool okBoss = loadWavFile(BGM_BOSS_WAV, bossBgm_);
        buildSynthesizedSfx();

        if (!okNormal) {
            OutputDebugStringW(L"[Audio] '기본 bgm.wav' 로드 실패 (실행 폴더 위치 및 PCM WAV 포맷 확인)\n");
        }
        if (!okBoss) {
            OutputDebugStringW(L"[Audio] '보스 bgm.wav' 로드 실패 (실행 폴더 위치 및 PCM WAV 포맷 확인)\n");
        }

        WAVEFORMATEX wfx = {};
        wfx.wFormatTag = WAVE_FORMAT_PCM;
        wfx.nChannels = 2;
        wfx.nSamplesPerSec = MIX_SAMPLE_RATE;
        wfx.wBitsPerSample = 16;
        wfx.nBlockAlign = wfx.nChannels * (wfx.wBitsPerSample / 8);
        wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;

        MMRESULT res = waveOutOpen(&hWaveOut_, WAVE_MAPPER, &wfx, 0, 0, CALLBACK_NULL);
        if (res != MMSYSERR_NOERROR) {
            wchar_t errBuf[128];
            swprintf_s(errBuf, L"[Audio] waveOutOpen 실패 (코드: %u)\n", res);
            OutputDebugStringW(errBuf);
            hWaveOut_ = nullptr;
            return;
        }

        for (int i = 0; i < NUM_BUFFERS; i++) {
            bufSamples_[i].resize(BUFFER_FRAMES * 2, 0);
            memset(&hdr_[i], 0, sizeof(WAVEHDR));
            hdr_[i].lpData = reinterpret_cast<LPSTR>(bufSamples_[i].data());
            hdr_[i].dwBufferLength = static_cast<DWORD>(bufSamples_[i].size() * sizeof(int16_t));
            waveOutPrepareHeader(hWaveOut_, &hdr_[i], sizeof(WAVEHDR));
        }

        running_.store(true);
        audioThread_ = thread(&AudioEngine::mixerLoop, this);
    }

    void shutdown() {
        if (!running_.exchange(false)) return;
        if (audioThread_.joinable()) {
            audioThread_.join();
        }
        if (hWaveOut_) {
            waveOutReset(hWaveOut_);
            for (int i = 0; i < NUM_BUFFERS; i++) {
                waveOutUnprepareHeader(hWaveOut_, &hdr_[i], sizeof(WAVEHDR));
            }
            waveOutClose(hWaveOut_);
            hWaveOut_ = nullptr;
        }
    }

    void setBossActive(bool active) {
        bossActive_.store(active);
    }

    void setMuted(bool muted) {
        muted_.store(muted);
    }

    void resetBgmPositions() {
        lock_guard<mutex> lk(sfxMutex_);
        normalCursor_ = 0;
        bossCursor_ = 0;
        activeSfx_.clear();
        bossActive_.store(false);
        muted_.store(false);
    }

    void playMissileSound(bool isRocket = false) {
        if (muted_.load()) return;
        lock_guard<mutex> lk(sfxMutex_);
        ActiveSfx inst;
        inst.samples = isRocket ? rocketSfx_ : missileSfx_;
        inst.cursor = 0;
        inst.gain = isRocket ? 0.34f : 0.24f;
        if (activeSfx_.size() < 24) {
            activeSfx_.push_back(move(inst));
        }
    }

    void playHitSound() {
        if (muted_.load()) return;
        lock_guard<mutex> lk(sfxMutex_);
        ActiveSfx inst;
        inst.samples = hitSfx_;
        inst.cursor = 0;
        inst.gain = 0.26f;
        if (activeSfx_.size() < 24) {
            activeSfx_.push_back(move(inst));
        }
    }

private:
    static constexpr int MIX_SAMPLE_RATE = 44100;
    static constexpr int NUM_BUFFERS = 4;
    static constexpr int BUFFER_FRAMES = 1024;
    static constexpr float BGM_GAIN = 0.08f;

    HWAVEOUT hWaveOut_ = nullptr;
    WAVEHDR hdr_[NUM_BUFFERS] = {};
    vector<int16_t> bufSamples_[NUM_BUFFERS];

    thread audioThread_;
    atomic<bool> running_{ false };
    atomic<bool> bossActive_{ false };
    atomic<bool> muted_{ false };

    PcmTrack normalBgm_;
    PcmTrack bossBgm_;
    size_t normalCursor_ = 0;
    size_t bossCursor_ = 0;

    vector<int16_t> missileSfx_;
    vector<int16_t> rocketSfx_;
    vector<int16_t> hitSfx_;

    mutex sfxMutex_;
    vector<ActiveSfx> activeSfx_;

    static uint16_t readU16(const uint8_t* p) {
        return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
    }

    static uint32_t readU32(const uint8_t* p) {
        return static_cast<uint32_t>(p[0]) |
            (static_cast<uint32_t>(p[1]) << 8) |
            (static_cast<uint32_t>(p[2]) << 16) |
            (static_cast<uint32_t>(p[3]) << 24);
    }

    static vector<int16_t> resampleStereoToMix(const vector<int16_t>& src, int srcRate) {
        size_t srcFrames = src.size() / 2;
        if (srcFrames == 0 || srcRate <= 0) return {};
        if (srcRate == MIX_SAMPLE_RATE) return src;

        double ratio = static_cast<double>(srcRate) / static_cast<double>(MIX_SAMPLE_RATE);
        size_t dstFrames = max<size_t>(1, static_cast<size_t>(srcFrames / ratio));
        vector<int16_t> dst(dstFrames * 2, 0);

        for (size_t i = 0; i < dstFrames; i++) {
            double srcPos = i * ratio;
            size_t idx0 = min<size_t>(static_cast<size_t>(srcPos), srcFrames - 1);
            size_t idx1 = min<size_t>(idx0 + 1, srcFrames - 1);
            double frac = srcPos - static_cast<double>(idx0);

            double l = src[idx0 * 2] * (1.0 - frac) + src[idx1 * 2] * frac;
            double r = src[idx0 * 2 + 1] * (1.0 - frac) + src[idx1 * 2 + 1] * frac;
            dst[i * 2] = static_cast<int16_t>(clampFloat(static_cast<float>(l), -32768.0f, 32767.0f));
            dst[i * 2 + 1] = static_cast<int16_t>(clampFloat(static_cast<float>(r), -32768.0f, 32767.0f));
        }
        return dst;
    }

    bool loadWavFile(const wchar_t* path, PcmTrack& outTrack) {
        ifstream ifs(path, ios::binary);
        if (!ifs.is_open()) return false;

        vector<uint8_t> bytes((istreambuf_iterator<char>(ifs)), istreambuf_iterator<char>());
        if (bytes.size() < 44) return false;
        if (memcmp(bytes.data(), "RIFF", 4) != 0 || memcmp(bytes.data() + 8, "WAVE", 4) != 0) return false;

        uint16_t audioFormat = 0;
        uint16_t numChannels = 0;
        uint32_t sampleRate = 44100;
        uint16_t bitsPerSample = 16;
        const uint8_t* dataPtr = nullptr;
        uint32_t dataBytes = 0;

        size_t pos = 12;
        while (pos + 8 <= bytes.size()) {
            char chunkId[4];
            memcpy(chunkId, bytes.data() + pos, 4);
            uint32_t chunkSize = readU32(bytes.data() + pos + 4);
            size_t payloadPos = pos + 8;
            if (payloadPos + chunkSize > bytes.size()) break;

            if (memcmp(chunkId, "fmt ", 4) == 0 && chunkSize >= 16) {
                audioFormat = readU16(bytes.data() + payloadPos);
                numChannels = readU16(bytes.data() + payloadPos + 2);
                sampleRate = readU32(bytes.data() + payloadPos + 4);
                bitsPerSample = readU16(bytes.data() + payloadPos + 14);
            }
            else if (memcmp(chunkId, "data", 4) == 0) {
                dataPtr = bytes.data() + payloadPos;
                dataBytes = chunkSize;
            }

            pos = payloadPos + chunkSize + (chunkSize & 1);
        }

        if (!dataPtr || dataBytes == 0 || numChannels == 0 || sampleRate == 0) return false;
        if (audioFormat != 1 && audioFormat != 3) return false;

        vector<int16_t> rawStereo;
        size_t totalFrames = 0;

        if (audioFormat == 1 && bitsPerSample == 16) {
            totalFrames = dataBytes / (numChannels * sizeof(int16_t));
            rawStereo.resize(totalFrames * 2);
            const int16_t* src = reinterpret_cast<const int16_t*>(dataPtr);
            for (size_t i = 0; i < totalFrames; i++) {
                int16_t l = src[i * numChannels];
                int16_t r = (numChannels >= 2) ? src[i * numChannels + 1] : l;
                rawStereo[i * 2] = l;
                rawStereo[i * 2 + 1] = r;
            }
        }
        else if (audioFormat == 1 && bitsPerSample == 8) {
            totalFrames = dataBytes / numChannels;
            rawStereo.resize(totalFrames * 2);
            for (size_t i = 0; i < totalFrames; i++) {
                int16_t l = static_cast<int16_t>((dataPtr[i * numChannels] - 128) * 256);
                int16_t r = (numChannels >= 2) ? static_cast<int16_t>((dataPtr[i * numChannels + 1] - 128) * 256) : l;
                rawStereo[i * 2] = l;
                rawStereo[i * 2 + 1] = r;
            }
        }
        else if (audioFormat == 3 && bitsPerSample == 32) {
            totalFrames = dataBytes / (numChannels * sizeof(float));
            rawStereo.resize(totalFrames * 2);
            const float* src = reinterpret_cast<const float*>(dataPtr);
            for (size_t i = 0; i < totalFrames; i++) {
                float fl = clampFloat(src[i * numChannels], -1.0f, 1.0f);
                float fr = (numChannels >= 2) ? clampFloat(src[i * numChannels + 1], -1.0f, 1.0f) : fl;
                rawStereo[i * 2] = static_cast<int16_t>(fl * 32767.0f);
                rawStereo[i * 2 + 1] = static_cast<int16_t>(fr * 32767.0f);
            }
        }
        else {
            return false;
        }

        outTrack.samples = resampleStereoToMix(rawStereo, static_cast<int>(sampleRate));
        outTrack.channels = 2;
        outTrack.sampleRate = MIX_SAMPLE_RATE;
        return !outTrack.samples.empty();
    }

    void buildSynthesizedSfx() {
        const int sr = MIX_SAMPLE_RATE;

        {
            int len = static_cast<int>(sr * 0.09f);
            missileSfx_.resize(len * 2);
            float phase = 0.0f;
            for (int i = 0; i < len; i++) {
                float t = static_cast<float>(i) / static_cast<float>(len);
                float env = 1.0f - t;
                float freq = 920.0f - 540.0f * t;
                phase += freq / sr;
                float wave = (sin(phase * 2.0f * PI_F) >= 0.0f) ? 0.65f : -0.65f;
                int16_t s = static_cast<int16_t>(wave * env * 22000.0f);
                missileSfx_[i * 2] = s;
                missileSfx_[i * 2 + 1] = s;
            }
        }

        {
            int len = static_cast<int>(sr * 0.14f);
            rocketSfx_.resize(len * 2);
            float phase = 0.0f;
            for (int i = 0; i < len; i++) {
                float t = static_cast<float>(i) / static_cast<float>(len);
                float env = (1.0f - t) * (1.0f - t);
                float freq = 340.0f - 230.0f * t;
                phase += freq / sr;
                float wave = sin(phase * 2.0f * PI_F) * 0.8f + ((rand() % 200) / 100.0f - 1.0f) * 0.2f;
                int16_t s = static_cast<int16_t>(clampFloat(wave * env, -1.0f, 1.0f) * 25000.0f);
                rocketSfx_[i * 2] = s;
                rocketSfx_[i * 2 + 1] = s;
            }
        }

        {
            int len = static_cast<int>(sr * 0.065f);
            hitSfx_.resize(len * 2);
            float phase = 0.0f;
            for (int i = 0; i < len; i++) {
                float t = static_cast<float>(i) / static_cast<float>(len);
                float env = pow(1.0f - t, 1.6f);
                float freq = 260.0f - 150.0f * t;
                phase += freq / sr;
                float noise = (static_cast<float>(rand()) / static_cast<float>(RAND_MAX)) * 2.0f - 1.0f;
                float tone = sin(phase * 2.0f * PI_F);
                float mixVal = (tone * 0.55f + noise * 0.45f) * env;
                int16_t s = static_cast<int16_t>(clampFloat(mixVal, -1.0f, 1.0f) * 24000.0f);
                hitSfx_[i * 2] = s;
                hitSfx_[i * 2 + 1] = s;
            }
        }
    }

    void fillBuffer(int idx) {
        vector<int16_t>& out = bufSamples_[idx];
        bool useBoss = bossActive_.load();
        bool isMuted = muted_.load();
        PcmTrack& activeTrack = useBoss ? bossBgm_ : normalBgm_;
        size_t& cursor = useBoss ? bossCursor_ : normalCursor_;

        lock_guard<mutex> lk(sfxMutex_);

        for (int f = 0; f < BUFFER_FRAMES; f++) {
            float mixL = 0.0f;
            float mixR = 0.0f;

            if (!activeTrack.samples.empty()) {
                size_t totalFrames = activeTrack.samples.size() / 2;
                if (totalFrames > 0) {
                    size_t frameIdx = cursor % totalFrames;
                    if (!isMuted) {
                        mixL += (activeTrack.samples[frameIdx * 2] / 32768.0f) * BGM_GAIN;
                        mixR += (activeTrack.samples[frameIdx * 2 + 1] / 32768.0f) * BGM_GAIN;
                    }
                    cursor = (cursor + 1) % totalFrames;
                }
            }

            for (size_t s = 0; s < activeSfx_.size(); ) {
                ActiveSfx& fx = activeSfx_[s];
                if (fx.cursor + 1 < fx.samples.size()) {
                    if (!isMuted) {
                        mixL += (fx.samples[fx.cursor] / 32768.0f) * fx.gain;
                        mixR += (fx.samples[fx.cursor + 1] / 32768.0f) * fx.gain;
                    }
                    fx.cursor += 2;
                    s++;
                }
                else {
                    activeSfx_.erase(activeSfx_.begin() + s);
                }
            }

            out[f * 2] = static_cast<int16_t>(clampFloat(mixL, -1.0f, 1.0f) * 32767.0f);
            out[f * 2 + 1] = static_cast<int16_t>(clampFloat(mixR, -1.0f, 1.0f) * 32767.0f);
        }

        hdr_[idx].dwFlags &= ~WHDR_DONE;
        waveOutWrite(hWaveOut_, &hdr_[idx], sizeof(WAVEHDR));
    }

    void mixerLoop() {
        for (int i = 0; i < NUM_BUFFERS; i++) {
            fillBuffer(i);
        }

        int nextIdx = 0;
        while (running_.load()) {
            if (hdr_[nextIdx].dwFlags & WHDR_DONE) {
                fillBuffer(nextIdx);
                nextIdx = (nextIdx + 1) % NUM_BUFFERS;
            }
            else {
                Sleep(4);
            }
        }
    }
};

AudioEngine gAudio;

struct UpgradeChoice {
    int slot;
    int kind;
    wstring title;
    wstring desc;
};

struct Enemy {
    float x, y;
    int hp;
    int maxHp;
    float speed;
    float slowTimer = 0.0f;
    float slowFactor = 1.0f;
    int contactDamage;
    int kind;
    bool isFinalBoss = false;
    int sheetCol;
    int sheetRow;
    int bossIndex;
    int drawSize;
    bool facingLeft;
    float attackTimer = 1.5f;
    float spiralAngle = 0.0f;
    int patternStep = 0;
};

struct Projectile {
    float x, y;
    float vx, vy;
    int weaponType;
    int damage;
    float splashRadius;
    int splashDamage;
    int radius;
    float life;
    bool piercing;
    float orbitAngle;
    float hitCooldown;
};

struct EnemyProjectile {
    float x, y;
    float vx, vy;
    int damage;
    float radius;
    float life;
    bool isHiddenDanmaku;
};

struct ExplosionEffect {
    float x, y;
    float radius;
    float life;
    float maxLife;
};

struct DamagePopup {
    float x, y;
    int amount;
    float life;
    float maxLife;
};

struct Gem {
    float x, y;
    int xp;
};

struct HealPack {
    float x, y;
    int healAmount;
    float life;
};

struct SpriteCache {
    Bitmap* backBuffer = nullptr;
    Graphics* backGraphics = nullptr;

    Bitmap* mapImg = nullptr;
    Bitmap* titleArtImg = nullptr;
    Bitmap* playerWalkImg[2] = { nullptr, nullptr };
    Bitmap* playerIdleImg[2] = { nullptr, nullptr };
    Bitmap* weaponImg[4] = { nullptr, nullptr, nullptr, nullptr };
    Bitmap* bossImg[4] = { nullptr, nullptr, nullptr, nullptr };
    Bitmap* hiddenBossImg = nullptr;
    Bitmap* monsterCell[SHEET_ROWS][SHEET_COLS] = {};
    Bitmap* rocketExplosionImg = nullptr;
    Bitmap* healPackImg = nullptr;

    FontFamily* fontFamily = nullptr;
    Font* hudFont = nullptr;
    Font* titleFont = nullptr;
    Font* itemFont = nullptr;
    Font* descFont = nullptr;
    Font* bigFont = nullptr;
    Font* alertFont = nullptr;
    Font* damageFont = nullptr;

    SolidBrush* gemBrush = nullptr;
    SolidBrush* healFallbackBrush = nullptr;
    SolidBrush* expFallbackBrush = nullptr;
    SolidBrush* hudBgBrush = nullptr;
    SolidBrush* dimBrush = nullptr;
    SolidBrush* cardBgBrush = nullptr;
    SolidBrush* hitFlashBrush = nullptr;
    SolidBrush* whiteBrush = nullptr;
    SolidBrush* accentBrush = nullptr;
    SolidBrush* subBrush = nullptr;
    SolidBrush* barBgBrush = nullptr;
    SolidBrush* boss1Brush = nullptr;
    SolidBrush* boss2Brush = nullptr;
    SolidBrush* bossAlertBrush = nullptr;
    SolidBrush* alertShadowBrush = nullptr;
    SolidBrush* danmakuOuterBrush = nullptr;
    SolidBrush* danmakuCoreBrush = nullptr;
    SolidBrush* hiddenDanmakuOuterBrush = nullptr;
    SolidBrush* hiddenDanmakuCoreBrush = nullptr;
    Pen* cardBorderPen = nullptr;
    Pen* altarPen = nullptr;
};

struct GameState {
    int viewW = DEFAULT_WIN_W;
    int viewH = DEFAULT_WIN_H;
    bool isFullscreen = false;
    WINDOWPLACEMENT prevPlacement = {};

    bool titleScreen = true;

    float px = MAP_W * 0.5f;
    float py = MAP_H * 0.5f + 120.0f;
    float playerSpeed = 245.0f;
    bool facingLeft = false;
    bool isMoving = false;
    float walkAnimTimer = 0.0f;
    int walkFrame = 0;
    float idleAnimTimer = 0.0f;
    int idleFrame = 0;
    float idleSwayPhase = 0.0f;

    float camX = 0.0f;
    float camY = 0.0f;

    int hp = 120;
    int maxHp = 120;
    int xp = 0;
    int nextXp = 55;
    int level = 1;
    int kills = 0;
    int bossesDefeated = 0;
    int attackBonus = 0;
    float cooldownScale = 1.0f;

    int wpnLevel[4] = { 1, 0, 0, 0 };
    int wpnExtraCount[4] = { 0, 0, 0, 0 };
    float wpnTimer[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    float sawOrbitAngle = 0.0f;

    float elapsedTime = 0.0f;
    float spawnTimer = 0.0f;
    float hitCooldown = 0.0f;
    float flashTimer = 0.0f;
    float bossAlertTimer = 0.0f;
    float deathFadeAlpha = 0.0f;

    bool spawned5m = false;
    bool spawned10m = false;
    bool spawned15m = false;
    bool spawned20m = false;
    bool finalBossSpawned = false;
    bool gameOver = false;
    bool giveUpSelected = false;
    bool victory = false;

    bool levelUpMenu = false;
    float menuLockTimer = 0.0f;
    wstring statusBanner = L"WASD 이동 | Alt+Enter 전체화면 | 5분마다 보스 출현";
    float bannerTimer = 4.0f;
    vector<UpgradeChoice> choices;

    vector<Enemy> enemies;
    vector<Projectile> projectiles;
    vector<EnemyProjectile> enemyProjectiles;
    vector<ExplosionEffect> explosions;
    vector<DamagePopup> damagePopups;
    vector<Gem> gems;
    vector<HealPack> healPacks;

    SpriteCache cache;
};

GameState gGame;

const RectF BTN_START_RECT(412.0f, 395.0f, 200.0f, 56.0f);
const RectF BTN_RESTART_RECT(312.0f, 355.0f, 180.0f, 54.0f);
const RectF BTN_GIVEUP_RECT(532.0f, 355.0f, 180.0f, 54.0f);

bool isPointInRectF(const RectF& r, float x, float y) {
    return (x >= r.X && x <= r.X + r.Width && y >= r.Y && y <= r.Y + r.Height);
}

float getDistSq(float x1, float y1, float x2, float y2) {
    float dx = x2 - x1;
    float dy = y2 - y1;
    return dx * dx + dy * dy;
}

void updateCamera() {
    gGame.camX = clampFloat(gGame.px - DEFAULT_WIN_W * 0.5f, 0.0f, static_cast<float>(MAP_W - DEFAULT_WIN_W));
    gGame.camY = clampFloat(gGame.py - DEFAULT_WIN_H * 0.5f, 0.0f, static_cast<float>(MAP_H - DEFAULT_WIN_H));
}

void toggleFullscreen(HWND hwnd) {
    DWORD dwStyle = GetWindowLongW(hwnd, GWL_STYLE);
    if (!gGame.isFullscreen) {
        MONITORINFO mi = { sizeof(mi) };
        if (GetWindowPlacement(hwnd, &gGame.prevPlacement) &&
            GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi)) {
            SetWindowLongW(hwnd, GWL_STYLE, dwStyle & ~WS_OVERLAPPEDWINDOW);
            SetWindowPos(
                hwnd,
                HWND_TOP,
                mi.rcMonitor.left,
                mi.rcMonitor.top,
                mi.rcMonitor.right - mi.rcMonitor.left,
                mi.rcMonitor.bottom - mi.rcMonitor.top,
                SWP_NOOWNERZORDER | SWP_FRAMECHANGED
            );
            gGame.isFullscreen = true;
        }
    }
    else {
        SetWindowLongW(hwnd, GWL_STYLE, dwStyle | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(hwnd, &gGame.prevPlacement);
        SetWindowPos(
            hwnd,
            nullptr,
            0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED
        );
        gGame.isFullscreen = false;
    }

    RECT rc;
    if (GetClientRect(hwnd, &rc)) {
        gGame.viewW = max(1, static_cast<int>(rc.right - rc.left));
        gGame.viewH = max(1, static_cast<int>(rc.bottom - rc.top));
    }
}

void syncBossBgmState() {
    if (gGame.titleScreen) {
        gAudio.setBossActive(false);
        return;
    }
    bool hasBoss = false;
    for (const Enemy& e : gGame.enemies) {
        if (e.kind == 1 || e.kind == 2) {
            hasBoss = true;
            break;
        }
    }
    gAudio.setBossActive(hasBoss);
}

void setBanner(const wstring& text, float duration = 3.0f) {
    gGame.statusBanner = text;
    gGame.bannerTimer = duration;
}

void startGameFromTitle() {
    SpriteCache keptCache = gGame.cache;
    int keepW = gGame.viewW;
    int keepH = gGame.viewH;
    bool keepFs = gGame.isFullscreen;
    WINDOWPLACEMENT keepPlacement = gGame.prevPlacement;

    gGame = GameState();
    gGame.titleScreen = false;
    gGame.cache = keptCache;
    gGame.viewW = keepW;
    gGame.viewH = keepH;
    gGame.isFullscreen = keepFs;
    gGame.prevPlacement = keepPlacement;
    updateCamera();
    gAudio.resetBgmPositions();
    setBanner(L"사냥 시작! WASD 이동 | 5분마다 보스 출현", 3.5f);
}

void resetGameForRestart() {
    SpriteCache keptCache = gGame.cache;
    int keepW = gGame.viewW;
    int keepH = gGame.viewH;
    bool keepFs = gGame.isFullscreen;
    WINDOWPLACEMENT keepPlacement = gGame.prevPlacement;

    gGame = GameState();
    gGame.titleScreen = false;
    gGame.cache = keptCache;
    gGame.viewW = keepW;
    gGame.viewH = keepH;
    gGame.isFullscreen = keepFs;
    gGame.prevPlacement = keepPlacement;
    updateCamera();
    gAudio.resetBgmPositions();
    setBanner(L"재시작 완료! WASD로 이동하세요.", 3.0f);
}

void triggerGiveUp(HWND hwnd) {
    gGame.giveUpSelected = true;
    gAudio.setMuted(true);
    if (hwnd) {
        DestroyWindow(hwnd);
    }
}

void spawnDamagePopup(float x, float y, int amount) {
    if (amount <= 0) return;
    DamagePopup dp;
    float jitterX = static_cast<float>((rand() % 25) - 12);
    float jitterY = static_cast<float>((rand() % 13) - 18);
    dp.x = x + jitterX;
    dp.y = y + jitterY;
    dp.amount = amount;
    dp.maxLife = 0.65f;
    dp.life = dp.maxLife;
    gGame.damagePopups.push_back(dp);
}

void applyEnemyDamage(Enemy& target, int amount) {
    if (amount <= 0) return;
    target.hp -= amount;
    spawnDamagePopup(target.x, target.y, amount);
    gAudio.playHitSound();
}

void damagePlayer(int amount) {
    if (amount <= 0 || gGame.titleScreen || gGame.hitCooldown > 0.0f || gGame.gameOver || gGame.victory) return;
    gGame.hp -= amount;
    gGame.hitCooldown = 0.60f;
    gGame.flashTimer = 0.14f;
    if (gGame.hp <= 0) {
        gGame.hp = 0;
        gGame.gameOver = true;
        gGame.deathFadeAlpha = 0.0f;
        gGame.levelUpMenu = false;
    }
}

float getHealDropChance() {
    float chance = 0.10f - gGame.bossesDefeated * 0.0125f;
    return clampFloat(chance, 0.05f, 0.10f);
}

wstring getWeaponName(int wpn) {
    if (wpn == WPN_METEOR) return L"보라 유성탄";
    if (wpn == WPN_SAW) return L"분홍 회전 톱날";
    if (wpn == WPN_ROCKET) return L"보라-분홍 폭발 미사일";
    return L"네온 전기구체";
}

int getWeaponShotCount(int wpn) {
    int lv = gGame.wpnLevel[wpn];
    if (lv <= 0) return 0;

    return 1 + gGame.wpnExtraCount[wpn];
}

float getRocketSplashRadius() {
    int lv = gGame.wpnLevel[WPN_ROCKET];
    int extra = gGame.wpnExtraCount[WPN_ROCKET];
    float baseRadius = 52.0f;
    float growth = extra * 14.0f + max(0, lv - 1) * 6.0f;
    return baseRadius + growth;
}

float estimatePlayerDps() {
    float baseIntervals[4] = { 1.15f, 1.55f, 1.25f, 1.75f };
    float totalDps = 0.0f;

    for (int w = 0; w < 4; w++) {
        int lv = gGame.wpnLevel[w];
        if (lv <= 0) continue;

        int shots = getWeaponShotCount(w);
        float interval = max(0.15f, baseIntervals[w] * gGame.cooldownScale);
        float perShotDmg = 0.0f;

        if (w == WPN_METEOR) {
            perShotDmg = static_cast<float>(15 + gGame.attackBonus + (lv - 1) * 4);
        }
        else if (w == WPN_SAW) {
            perShotDmg = static_cast<float>(21 + gGame.attackBonus + (lv - 1) * 5);
        }
        else if (w == WPN_ROCKET) {
            float direct = static_cast<float>(34 + gGame.attackBonus * 2 + (lv - 1) * 9);
            float splash = static_cast<float>(26 + gGame.attackBonus + (lv - 1) * 7) * 0.6f;
            perShotDmg = direct + splash;
        }
        else if (w == WPN_ORB) {
            perShotDmg = static_cast<float>(10 + gGame.attackBonus + (lv - 1) * 3) * 1.4f;
        }

        totalDps += (perShotDmg * shots) / interval;
    }

    return max(20.0f, totalDps);
}

float getMonsterSpawnInterval() {
    float levelFactor = (gGame.level - 1) * 0.045f;
    float timeFactor = (gGame.elapsedTime / 180.0f) * 0.03f;
    float interval = 0.92f - levelFactor - timeFactor;
    return clampFloat(interval, 0.18f, 0.92f);
}

// 무기 스프라이트를 보라색과 분홍색이 섞인 톤으로 변환
Bitmap* tintWeaponPurplePink(Bitmap* src, int variantIndex) {
    if (!src || src->GetLastStatus() != Ok) return nullptr;

    UINT w = src->GetWidth();
    UINT h = src->GetHeight();
    Bitmap* out = new Bitmap(w, h, PixelFormat32bppARGB);

    Rect rect(0, 0, static_cast<INT>(w), static_cast<INT>(h));
    BitmapData srcData;
    BitmapData dstData;
    if (src->LockBits(&rect, ImageLockModeRead, PixelFormat32bppARGB, &srcData) != Ok) {
        delete out;
        return nullptr;
    }
    if (out->LockBits(&rect, ImageLockModeWrite, PixelFormat32bppARGB, &dstData) != Ok) {
        src->UnlockBits(&srcData);
        delete out;
        return nullptr;
    }

    const uint8_t* sRow = static_cast<const uint8_t*>(srcData.Scan0);
    uint8_t* dRow = static_cast<uint8_t*>(dstData.Scan0);

    for (UINT y = 0; y < h; y++) {
        for (UINT x = 0; x < w; x++) {
            const uint8_t* sp = sRow + y * srcData.Stride + x * 4;
            uint8_t* dp = dRow + y * dstData.Stride + x * 4;

            uint8_t b = sp[0];
            uint8_t g = sp[1];
            uint8_t r = sp[2];
            uint8_t a = sp[3];

            if (a == 0) {
                dp[0] = 0;
                dp[1] = 0;
                dp[2] = 0;
                dp[3] = 0;
                continue;
            }

            float lum = (0.299f * r + 0.587f * g + 0.114f * b) / 255.0f;
            float wave = 0.5f + 0.5f * sin((static_cast<float>(x) * 0.16f + static_cast<float>(y) * 0.12f) + variantIndex * 1.4f);

            float targetR = (155.0f * (1.0f - wave) + 255.0f * wave) * (0.35f + 0.85f * lum);
            float targetG = (65.0f * (1.0f - wave) + 85.0f * wave) * (0.25f + 0.75f * lum);
            float targetB = (255.0f * (1.0f - wave) + 195.0f * wave) * (0.40f + 0.80f * lum);

            dp[0] = static_cast<uint8_t>(clampFloat(targetB, 0.0f, 255.0f));
            dp[1] = static_cast<uint8_t>(clampFloat(targetG, 0.0f, 255.0f));
            dp[2] = static_cast<uint8_t>(clampFloat(targetR, 0.0f, 255.0f));
            dp[3] = a;
        }
    }

    out->UnlockBits(&dstData);
    src->UnlockBits(&srcData);
    return out;
}

Bitmap* extractKeyedSprite(Bitmap* srcSheet, float nx, float ny, float nw, float nh, ImageAttributes* attr) {
    if (!srcSheet || srcSheet->GetLastStatus() != Ok) return nullptr;

    UINT sw = srcSheet->GetWidth();
    UINT sh = srcSheet->GetHeight();
    int sx = static_cast<int>(sw * nx);
    int sy = static_cast<int>(sh * ny);
    int cw = max(1, static_cast<int>(sw * nw));
    int ch = max(1, static_cast<int>(sh * nh));

    Bitmap* outBmp = new Bitmap(cw, ch, PixelFormat32bppARGB);
    Graphics og(outBmp);
    og.SetInterpolationMode(InterpolationModeNearestNeighbor);
    og.DrawImage(
        srcSheet,
        Rect(0, 0, cw, ch),
        sx, sy, cw, ch,
        UnitPixel,
        attr
    );
    return outBmp;
}

void initCache() {
    SpriteCache& c = gGame.cache;
    c.backBuffer = new Bitmap(DEFAULT_WIN_W, DEFAULT_WIN_H, PixelFormat32bppARGB);
    c.backGraphics = new Graphics(c.backBuffer);
    c.backGraphics->SetInterpolationMode(InterpolationModeNearestNeighbor);
    c.backGraphics->SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);

    Bitmap rawMap(MAP_FILE);
    if (rawMap.GetLastStatus() == Ok) {
        c.mapImg = new Bitmap(MAP_W, MAP_H, PixelFormat32bppARGB);
        Graphics mg(c.mapImg);
        mg.SetInterpolationMode(InterpolationModeHighQualityBilinear);
        mg.DrawImage(&rawMap, 0, 0, MAP_W, MAP_H);
    }

    Bitmap rawTitleArt(TITLE_ART_FILE);
    if (rawTitleArt.GetLastStatus() == Ok) {
        UINT tw = rawTitleArt.GetWidth();
        UINT th = rawTitleArt.GetHeight();
        c.titleArtImg = new Bitmap(tw, th, PixelFormat32bppARGB);
        Graphics tg(c.titleArtImg);
        tg.SetInterpolationMode(InterpolationModeNearestNeighbor);
        tg.DrawImage(&rawTitleArt, 0, 0, tw, th);
    }

    ImageAttributes whiteAttr;
    whiteAttr.SetColorKey(Color(235, 235, 235), Color(255, 255, 255), ColorAdjustTypeBitmap);

    ImageAttributes blackAttr;
    blackAttr.SetColorKey(Color(0, 0, 0), Color(20, 20, 20), ColorAdjustTypeBitmap);

    Bitmap rawWalk(PLAYER_WALK_FILE);
    if (rawWalk.GetLastStatus() == Ok) {
        c.playerWalkImg[0] = extractKeyedSprite(&rawWalk, 0.16f, 0.16f, 0.25f, 0.70f, &whiteAttr);
        c.playerWalkImg[1] = extractKeyedSprite(&rawWalk, 0.56f, 0.16f, 0.25f, 0.70f, &whiteAttr);
    }

    Bitmap rawIdle(PLAYER_IDLE_FILE);
    if (rawIdle.GetLastStatus() == Ok) {
        c.playerIdleImg[0] = extractKeyedSprite(&rawIdle, 0.17f, 0.18f, 0.25f, 0.68f, &blackAttr);
        c.playerIdleImg[1] = extractKeyedSprite(&rawIdle, 0.57f, 0.18f, 0.25f, 0.68f, &blackAttr);
    }

    Bitmap rawAssets(ASSETS_FILE);
    if (rawAssets.GetLastStatus() == Ok) {
        float colsX[4] = { 0.08f, 0.31f, 0.56f, 0.78f };
        float colsW[4] = { 0.15f, 0.16f, 0.18f, 0.16f };
        Bitmap* sheetWeapons[4] = { nullptr, nullptr, nullptr, nullptr };
        for (int i = 0; i < 4; i++) {
            sheetWeapons[i] = extractKeyedSprite(&rawAssets, colsX[i], 0.36f, colsW[i], 0.23f, &whiteAttr);
        }
        Bitmap* rawWpnSlots[4] = { sheetWeapons[2], sheetWeapons[1], sheetWeapons[0], sheetWeapons[3] };
        for (int w = 0; w < 4; w++) {
            c.weaponImg[w] = tintWeaponPurplePink(rawWpnSlots[w], w);
            delete rawWpnSlots[w];
        }

        float bossX[4] = { 0.04f, 0.29f, 0.52f, 0.75f };
        float bossW[4] = { 0.22f, 0.22f, 0.23f, 0.23f };
        for (int i = 0; i < 4; i++) {
            c.bossImg[i] = extractKeyedSprite(&rawAssets, bossX[i], 0.60f, bossW[i], 0.36f, &whiteAttr);
        }
    }

    Bitmap rawHiddenBoss(HIDDEN_BOSS_FILE);
    if (rawHiddenBoss.GetLastStatus() == Ok) {
        c.hiddenBossImg = extractKeyedSprite(&rawHiddenBoss, 0.02f, 0.02f, 0.96f, 0.96f, &whiteAttr);
    }

    Bitmap rawEffectHeal(EFFECT_HEAL_FILE);
    if (rawEffectHeal.GetLastStatus() == Ok) {
        Bitmap* rawExp = extractKeyedSprite(&rawEffectHeal, 0.07f, 0.06f, 0.40f, 0.88f, &whiteAttr);
        c.rocketExplosionImg = tintWeaponPurplePink(rawExp, 2);
        delete rawExp;
        c.healPackImg = extractKeyedSprite(&rawEffectHeal, 0.53f, 0.15f, 0.42f, 0.72f, &whiteAttr);
    }

    Bitmap rawMonster(MONSTER_FILE);
    if (rawMonster.GetLastStatus() == Ok) {
        float cellW = 1.0f / SHEET_COLS;
        float cellH = 1.0f / SHEET_ROWS;
        for (int r = 0; r < SHEET_ROWS; r++) {
            for (int col = 0; col < SHEET_COLS; col++) {
                c.monsterCell[r][col] = extractKeyedSprite(
                    &rawMonster,
                    col * cellW,
                    r * cellH,
                    cellW,
                    cellH,
                    &whiteAttr
                );
            }
        }
    }

    c.fontFamily = new FontFamily(L"Malgun Gothic");
    c.hudFont = new Font(c.fontFamily, 14, FontStyleBold, UnitPixel);
    c.titleFont = new Font(c.fontFamily, 24, FontStyleBold, UnitPixel);
    c.itemFont = new Font(c.fontFamily, 15, FontStyleBold, UnitPixel);
    c.descFont = new Font(c.fontFamily, 12, FontStyleRegular, UnitPixel);
    c.bigFont = new Font(c.fontFamily, 34, FontStyleBold, UnitPixel);
    c.alertFont = new Font(c.fontFamily, 30, FontStyleBold, UnitPixel);
    c.damageFont = new Font(c.fontFamily, 15, FontStyleBold, UnitPixel);

    c.gemBrush = new SolidBrush(Color(255, 210, 95, 255));
    c.healFallbackBrush = new SolidBrush(Color(255, 80, 255, 130));
    c.expFallbackBrush = new SolidBrush(Color(125, 235, 80, 220));
    c.hudBgBrush = new SolidBrush(Color(195, 10, 14, 26));
    c.dimBrush = new SolidBrush(Color(190, 8, 10, 18));
    c.cardBgBrush = new SolidBrush(Color(238, 24, 30, 52));
    c.hitFlashBrush = new SolidBrush(Color(55, 255, 50, 80));
    c.whiteBrush = new SolidBrush(Color(255, 245, 250, 255));
    c.accentBrush = new SolidBrush(Color(255, 235, 120, 255));
    c.subBrush = new SolidBrush(Color(255, 210, 220, 235));
    c.barBgBrush = new SolidBrush(Color(220, 25, 25, 35));
    c.boss1Brush = new SolidBrush(Color(255, 255, 140, 0));
    c.boss2Brush = new SolidBrush(Color(255, 255, 50, 130));
    c.bossAlertBrush = new SolidBrush(Color(255, 255, 40, 60));
    c.alertShadowBrush = new SolidBrush(Color(220, 15, 0, 0));
    c.danmakuOuterBrush = new SolidBrush(Color(235, 255, 55, 95));
    c.danmakuCoreBrush = new SolidBrush(Color(255, 255, 235, 175));
    c.hiddenDanmakuOuterBrush = new SolidBrush(Color(235, 210, 50, 255));
    c.hiddenDanmakuCoreBrush = new SolidBrush(Color(255, 255, 190, 255));
    c.cardBorderPen = new Pen(Color(255, 210, 110, 255), 2.0f);
    c.altarPen = new Pen(Color(150, 255, 60, 140), 2.5f);

    updateCamera();
}

void destroyCache() {
    SpriteCache& c = gGame.cache;

    delete c.mapImg;
    delete c.titleArtImg;
    delete c.playerWalkImg[0];
    delete c.playerWalkImg[1];
    delete c.playerIdleImg[0];
    delete c.playerIdleImg[1];
    delete c.hiddenBossImg;
    delete c.rocketExplosionImg;
    delete c.healPackImg;
    for (int i = 0; i < 4; i++) {
        delete c.weaponImg[i];
        delete c.bossImg[i];
    }
    for (int r = 0; r < SHEET_ROWS; r++) {
        for (int col = 0; col < SHEET_COLS; col++) {
            delete c.monsterCell[r][col];
        }
    }

    delete c.altarPen;
    delete c.cardBorderPen;
    delete c.hiddenDanmakuCoreBrush;
    delete c.hiddenDanmakuOuterBrush;
    delete c.danmakuCoreBrush;
    delete c.danmakuOuterBrush;
    delete c.alertShadowBrush;
    delete c.bossAlertBrush;
    delete c.boss2Brush;
    delete c.boss1Brush;
    delete c.barBgBrush;
    delete c.subBrush;
    delete c.accentBrush;
    delete c.whiteBrush;
    delete c.hitFlashBrush;
    delete c.cardBgBrush;
    delete c.dimBrush;
    delete c.hudBgBrush;
    delete c.expFallbackBrush;
    delete c.healFallbackBrush;
    delete c.gemBrush;

    delete c.damageFont;
    delete c.alertFont;
    delete c.bigFont;
    delete c.descFont;
    delete c.itemFont;
    delete c.titleFont;
    delete c.hudFont;
    delete c.fontFamily;

    delete c.backGraphics;
    delete c.backBuffer;
}

void spawnNormalEnemy() {
    if ((int)gGame.enemies.size() >= MAX_ENEMIES) return;

    Enemy e;
    int side = rand() % 4;
    if (side == 0) {
        e.x = gGame.camX + (rand() % DEFAULT_WIN_W);
        e.y = gGame.camY - 24.0f;
    }
    else if (side == 1) {
        e.x = gGame.camX + (rand() % DEFAULT_WIN_W);
        e.y = gGame.camY + DEFAULT_WIN_H + 24.0f;
    }
    else if (side == 2) {
        e.x = gGame.camX - 24.0f;
        e.y = gGame.camY + (rand() % DEFAULT_WIN_H);
    }
    else {
        e.x = gGame.camX + DEFAULT_WIN_W + 24.0f;
        e.y = gGame.camY + (rand() % DEFAULT_WIN_H);
    }

    e.x = clampFloat(e.x, 70.0f, MAP_W - 70.0f);
    e.y = clampFloat(e.y, 70.0f, MAP_H - 70.0f);

    e.kind = 0;
    e.isFinalBoss = false;
    e.maxHp = 28 + (gGame.level - 1) * 6;
    e.hp = e.maxHp;
    e.speed = 68.0f + (gGame.level - 1) * 4.5f;
    e.slowTimer = 0.0f;
    e.slowFactor = 1.0f;
    e.contactDamage = 8;
    e.sheetCol = rand() % SHEET_COLS;
    e.sheetRow = rand() % SHEET_ROWS;
    e.bossIndex = 0;
    e.drawSize = 44;
    e.facingLeft = (gGame.px < e.x);

    gGame.enemies.push_back(e);
}

void pushDanmakuShot(float x, float y, float angle, float speed, int damage, float radius, bool isHidden) {
    if ((int)gGame.enemyProjectiles.size() >= MAX_ENEMY_PROJECTILES) return;
    EnemyProjectile ep;
    ep.x = x;
    ep.y = y;
    ep.vx = cos(angle) * speed;
    ep.vy = sin(angle) * speed;
    ep.damage = damage;
    ep.radius = radius;
    ep.life = 5.5f;
    ep.isHiddenDanmaku = isHidden;
    gGame.enemyProjectiles.push_back(ep);
}

void fireBossDanmaku(Enemy& b) {
    bool isHidden = (b.kind == 2);
    int patternId = isHidden ? ((b.patternStep + 1) % 4) : (b.bossIndex % 4);
    int bulletDmg = max(6, static_cast<int>(round(b.contactDamage * 0.65f)));
    float bulletSpeed = (isHidden ? 235.0f : 195.0f) + b.bossIndex * 12.0f;
    float bulletRadius = isHidden ? 8.5f : 7.5f;

    if (patternId == 0) {
        int count = isHidden ? 20 : 14;
        float baseAngle = b.spiralAngle;
        for (int i = 0; i < count; i++) {
            float ang = baseAngle + (2.0f * PI_F * i) / static_cast<float>(count);
            pushDanmakuShot(b.x, b.y, ang, bulletSpeed, bulletDmg, bulletRadius, isHidden);
        }
        b.spiralAngle += 0.24f;
        b.attackTimer = isHidden ? 1.85f : 2.35f;
    }
    else if (patternId == 1) {
        int arms = isHidden ? 6 : 4;
        for (int i = 0; i < arms; i++) {
            float ang = b.spiralAngle + (2.0f * PI_F * i) / static_cast<float>(arms);
            pushDanmakuShot(b.x, b.y, ang, bulletSpeed * 1.05f, bulletDmg, bulletRadius, isHidden);
        }
        b.spiralAngle += 0.42f;
        b.attackTimer = isHidden ? 0.42f : 0.55f;
    }
    else if (patternId == 2) {
        float dx = gGame.px - b.x;
        float dy = gGame.py - b.y;
        float aimAng = atan2(dy, dx);
        int rays = isHidden ? 7 : 5;
        float span = isHidden ? 0.85f : 0.65f;
        for (int i = 0; i < rays; i++) {
            float t = (rays == 1) ? 0.0f : (static_cast<float>(i) / static_cast<float>(rays - 1) - 0.5f);
            float ang = aimAng + t * span;
            pushDanmakuShot(b.x, b.y, ang, bulletSpeed * 1.15f, bulletDmg, bulletRadius, isHidden);
        }
        b.attackTimer = isHidden ? 1.50f : 1.95f;
    }
    else {
        int count = isHidden ? 18 : 12;
        float offset = (b.patternStep % 2 == 0) ? 0.0f : (PI_F / count);
        for (int i = 0; i < count; i++) {
            float ang = offset + (2.0f * PI_F * i) / static_cast<float>(count);
            pushDanmakuShot(b.x, b.y, ang, bulletSpeed * 0.88f, bulletDmg, bulletRadius, isHidden);
            pushDanmakuShot(b.x, b.y, ang + 0.12f, bulletSpeed * 1.22f, bulletDmg, bulletRadius * 0.9f, isHidden);
        }
        b.attackTimer = isHidden ? 2.05f : 2.55f;
    }

    b.patternStep++;
}

void spawnBoss(bool isFinal = false) {
    Enemy b;
    b.x = MAP_W * 0.5f;
    b.y = MAP_H * 0.5f;
    b.isFinalBoss = isFinal;
    b.sheetCol = 0;
    b.sheetRow = 0;
    b.slowTimer = 0.0f;
    b.slowFactor = 1.0f;
    b.facingLeft = (gGame.px < b.x);
    b.attackTimer = 1.35f;
    b.spiralAngle = 0.0f;
    b.patternStep = 0;

    int stage = static_cast<int>(gGame.elapsedTime) / 300;
    if (stage < 1) stage = 1;

    float dps = estimatePlayerDps();
    float baseSeconds = isFinal ? 90.0f : 40.0f;
    int minBaseHp = isFinal ? 120 : 100;
    int baseBossHp = max(minBaseHp, static_cast<int>(round(dps * baseSeconds)));
    int baseBossAtk = 14 + stage * 4 + (gGame.level - 1) * 2;

    bool isHidden = ((rand() % 100) < 10);

    if (isHidden) {
        b.kind = 2;
        int minHiddenHp = isFinal ? 180 : 150;
        b.maxHp = max(minHiddenHp, static_cast<int>(round(baseBossHp * 1.5f)));
        b.hp = b.maxHp;
        b.speed = 64.0f + stage * 3.0f;
        b.contactDamage = baseBossAtk;
        b.bossIndex = 0;
        b.drawSize = 90;
        setBanner(isFinal
            ? L"최종 결전! [20분 히든 보스] 출현! 처치 시 클리어!"
            : L"경고! 중앙 제단에 [히든 보스] 출현! (무방해 60초 기준 HP)", 4.5f);
    }
    else {
        b.kind = 1;
        b.maxHp = baseBossHp;
        b.hp = b.maxHp;
        b.speed = 52.0f + stage * 2.5f;
        b.contactDamage = baseBossAtk;
        b.bossIndex = (stage - 1) % 4;
        b.drawSize = 76;
        setBanner(isFinal
            ? L"최종 결전! [20분 서버실 보스] 출현! 처치 시 클리어!"
            : L"경고! 중앙 제단에 [서버실 보스] 출현! (무방해 40초 기준 HP)", 4.5f);
    }

    gGame.bossAlertTimer = 3.0f;
    gGame.enemies.push_back(b);
    syncBossBgmState();
}

void getAimDir(float& outDx, float& outDy) {
    if (gGame.enemies.empty()) {
        outDx = gGame.facingLeft ? -1.0f : 1.0f;
        outDy = 0.0f;
        return;
    }

    int nearest = 0;
    float bestD2 = getDistSq(gGame.px, gGame.py, gGame.enemies[0].x, gGame.enemies[0].y);
    for (int i = 1; i < (int)gGame.enemies.size(); i++) {
        float d2 = getDistSq(gGame.px, gGame.py, gGame.enemies[i].x, gGame.enemies[i].y);
        if (d2 < bestD2) {
            bestD2 = d2;
            nearest = i;
        }
    }

    float dx = gGame.enemies[nearest].x - gGame.px;
    float dy = gGame.enemies[nearest].y - gGame.py;
    float len = sqrt(dx * dx + dy * dy);
    if (len < 0.001f) {
        outDx = 1.0f;
        outDy = 0.0f;
    }
    else {
        outDx = dx / len;
        outDy = dy / len;
    }
}

void applyOrbSlow(Enemy& target) {
    target.slowTimer = 2.0f;
    target.slowFactor = 0.70f;
}

void triggerRocketExplosion(float ex, float ey, float splashRadius, int splashDamage, int skipEnemyIndex = -1) {
    ExplosionEffect fx;
    fx.x = ex;
    fx.y = ey;
    fx.radius = splashRadius;
    fx.maxLife = 0.28f;
    fx.life = fx.maxLife;
    gGame.explosions.push_back(fx);

    for (int j = 0; j < (int)gGame.enemies.size(); j++) {
        if (j == skipEnemyIndex) continue;
        float hitR = splashRadius + gGame.enemies[j].drawSize * 0.35f;
        if (getDistSq(ex, ey, gGame.enemies[j].x, gGame.enemies[j].y) <= hitR * hitR) {
            applyEnemyDamage(gGame.enemies[j], splashDamage);
        }
    }
}

void syncSawRingProjectiles() {
    int desiredCount = getWeaponShotCount(WPN_SAW);
    if (desiredCount <= 0) return;

    int currentCount = 0;
    for (const Projectile& p : gGame.projectiles) {
        if (p.weaponType == WPN_SAW) currentCount++;
    }

    if (currentCount != desiredCount) {
        gGame.projectiles.erase(
            remove_if(gGame.projectiles.begin(), gGame.projectiles.end(),
                [](const Projectile& p) { return p.weaponType == WPN_SAW; }),
            gGame.projectiles.end()
        );

        int lv = gGame.wpnLevel[WPN_SAW];
        float orbitR = 56.0f + gGame.wpnExtraCount[WPN_SAW] * 5.0f;
        for (int i = 0; i < desiredCount; i++) {
            if ((int)gGame.projectiles.size() >= MAX_PROJECTILES) break;
            float phase = (2.0f * PI_F * i) / static_cast<float>(desiredCount);
            float ang = gGame.sawOrbitAngle + phase;
            Projectile p;
            p.x = gGame.px + cos(ang) * orbitR;
            p.y = gGame.py + sin(ang) * orbitR;
            p.vx = 0.0f;
            p.vy = 0.0f;
            p.weaponType = WPN_SAW;
            p.damage = 21 + gGame.attackBonus + (lv - 1) * 5;
            p.splashRadius = 0.0f;
            p.splashDamage = 0;
            p.radius = 16;
            p.life = 9999.0f;
            p.piercing = true;
            p.orbitAngle = phase;
            p.hitCooldown = 0.0f;
            gGame.projectiles.push_back(p);
        }
        gAudio.playMissileSound(false);
    }
}

void fireWeapon(int wpn) {
    int lv = gGame.wpnLevel[wpn];
    if (lv <= 0) return;

    if (wpn == WPN_SAW) {
        syncSawRingProjectiles();
        return;
    }

    int count = getWeaponShotCount(wpn);
    float aimX, aimY;
    getAimDir(aimX, aimY);

    if (wpn == WPN_METEOR) {
        for (int i = 0; i < count; i++) {
            if ((int)gGame.projectiles.size() >= MAX_PROJECTILES) break;
            float spread = (count == 1) ? 0.0f : ((i - (count - 1) * 0.5f) * 0.15f);
            float cs = cos(spread);
            float sn = sin(spread);
            Projectile p;
            p.x = gGame.px;
            p.y = gGame.py;
            p.vx = (aimX * cs - aimY * sn) * 520.0f;
            p.vy = (aimX * sn + aimY * cs) * 520.0f;
            p.weaponType = WPN_METEOR;
            p.damage = 15 + gGame.attackBonus + (lv - 1) * 4;
            p.splashRadius = 0.0f;
            p.splashDamage = 0;
            p.radius = 12;
            p.life = 1.6f;
            p.piercing = false;
            p.orbitAngle = 0.0f;
            p.hitCooldown = 0.0f;
            gGame.projectiles.push_back(p);
        }
        gAudio.playMissileSound(false);
    }
    else if (wpn == WPN_ROCKET) {
        float splashR = getRocketSplashRadius();
        for (int i = 0; i < count; i++) {
            if ((int)gGame.projectiles.size() >= MAX_PROJECTILES) break;
            float offset = (count == 1) ? 0.0f : ((i - (count - 1) * 0.5f) * 0.14f);
            float cs = cos(offset);
            float sn = sin(offset);
            Projectile p;
            p.x = gGame.px;
            p.y = gGame.py;
            p.vx = (aimX * cs - aimY * sn) * 410.0f;
            p.vy = (aimX * sn + aimY * cs) * 410.0f;
            p.weaponType = WPN_ROCKET;
            p.damage = 34 + gGame.attackBonus * 2 + (lv - 1) * 9;
            p.splashRadius = splashR;
            p.splashDamage = 26 + gGame.attackBonus + (lv - 1) * 7;
            p.radius = 16;
            p.life = 1.9f;
            p.piercing = false;
            p.orbitAngle = 0.0f;
            p.hitCooldown = 0.0f;
            gGame.projectiles.push_back(p);
        }
        gAudio.playMissileSound(true);
    }
    else if (wpn == WPN_ORB) {
        for (int i = 0; i < count; i++) {
            if ((int)gGame.projectiles.size() >= MAX_PROJECTILES) break;
            float spread = (count == 1) ? 0.0f : ((i - (count - 1) * 0.5f) * 0.22f);
            float cs = cos(spread);
            float sn = sin(spread);
            Projectile p;
            p.x = gGame.px;
            p.y = gGame.py;
            p.vx = (aimX * cs - aimY * sn) * 270.0f;
            p.vy = (aimX * sn + aimY * cs) * 270.0f;
            p.weaponType = WPN_ORB;
            p.damage = 10 + gGame.attackBonus + (lv - 1) * 3;
            p.splashRadius = 0.0f;
            p.splashDamage = 0;
            p.radius = 22;
            p.life = 2.5f;
            p.piercing = true;
            p.orbitAngle = 0.0f;
            p.hitCooldown = 0.0f;
            gGame.projectiles.push_back(p);
        }
        gAudio.playMissileSound(false);
    }
}

void openLevelUpMenu() {
    gGame.level++;
    gGame.nextXp += 38 + gGame.level * 12;
    gGame.choices.clear();

    vector<UpgradeChoice> pool;

    UpgradeChoice cOverclock;
    cOverclock.slot = 0;
    cOverclock.kind = 0;
    cOverclock.title = L"오버클럭 코어 (공격력 +6, 발사속도 향상)";
    cOverclock.desc = L"전체 무기 공격력 증가 및 발사 쿨다운 단축";
    pool.push_back(cOverclock);

    for (int w = 0; w < 4; w++) {
        UpgradeChoice cw;
        cw.slot = 0;
        cw.kind = w + 1;

        int nextLv = gGame.wpnLevel[w] + 1;
        int nextShots = (gGame.wpnLevel[w] == 0)
            ? 1
            : (getWeaponShotCount(w) + 1);

        if (gGame.wpnLevel[w] == 0) {
            cw.title = L"새 무기 획득: " + getWeaponName(w);
            if (w == WPN_ROCKET) {
                cw.desc = L"고위력 폭발 미사일 (기본 폭발 반경 52, 강화 시 확대)";
            }
            else if (w == WPN_ORB) {
                cw.desc = L"관통 전기구체 및 피격 몬스터 이동속도 30% 감소";
            }
            else if (w == WPN_SAW) {
                cw.desc = L"주변을 균등 간격으로 회전하는 톱날 해금";
            }
            else {
                cw.desc = L"무기 해금 (1회 발사 투사체 " + to_wstring(nextShots) + L"개)";
            }
        }
        else {
            cw.title = L"[" + getWeaponName(w) + L"] 강화 (Lv." + to_wstring(nextLv) + L")";
            if (w == WPN_SAW) {
                cw.desc = L"톱날 " + to_wstring(nextShots) + L"개가 균일한 각도로 간격을 유지하며 회전";
            }
            else if (w == WPN_ROCKET) {
                int nextRadius = static_cast<int>(round(getRocketSplashRadius() + 20.0f));
                cw.desc = L"투사체 " + to_wstring(nextShots) + L"개 발사 & 광역 폭발 반경 확대 (~" + to_wstring(nextRadius) + L")";
            }
            else {
                cw.desc = L"발사 투사체 수 +1 (총 " + to_wstring(nextShots) + L"개 발사)";
            }
        }
        pool.push_back(cw);
    }

    random_device rd;
    mt19937 gen(rd());
    shuffle(pool.begin(), pool.end(), gen);

    int pickCount = min(4, static_cast<int>(pool.size()));
    for (int i = 0; i < pickCount; i++) {
        pool[i].slot = i + 1;
        pool[i].title = L"[" + to_wstring(pool[i].slot) + L"] " + pool[i].title;
        gGame.choices.push_back(pool[i]);
    }

    gGame.levelUpMenu = true;
    gGame.menuLockTimer = 0.20f;
}

void applyChoice(int slotIndex) {
    if (!gGame.levelUpMenu) return;
    if (slotIndex < 0 || slotIndex >= (int)gGame.choices.size()) return;

    const UpgradeChoice& ch = gGame.choices[slotIndex];
    if (ch.kind == 0) {
        gGame.attackBonus += 6;
        gGame.cooldownScale = clampFloat(gGame.cooldownScale * 0.88f, 0.35f, 1.0f);
        setBanner(L"적용됨: 공격력 +6, 발사 주기 단축");
    }
    else {
        int w = ch.kind - 1;
        if (w >= 0 && w < 4) {
            bool wasUnlocked = (gGame.wpnLevel[w] > 0);
            gGame.wpnLevel[w]++;
            if (wasUnlocked) {
                gGame.wpnExtraCount[w]++;
            }
            if (w == WPN_SAW) {
                syncSawRingProjectiles();
            }
            else {
                gGame.wpnTimer[w] = 0.05f;
            }
            setBanner(L"적용됨: " + getWeaponName(w) + L" Lv." + to_wstring(gGame.wpnLevel[w]));
        }
    }

    gGame.levelUpMenu = false;
    gGame.choices.clear();
}

void giveBossReward(int kind, float bx, float by) {
    gGame.bossesDefeated++;
    int dropPct = static_cast<int>(round(getHealDropChance() * 100.0f));

    if (kind == 2) {
        int atkGain = 12;
        int maxHpGain = 20;
        int gemCount = 6;
        int gemXp = 14;
        gGame.attackBonus += atkGain;
        gGame.maxHp += maxHpGain;
        for (int i = 0; i < gemCount; i++) {
            Gem g;
            float offset = (i - (gemCount - 1) * 0.5f) * 16.0f;
            g.x = clampFloat(bx + offset, 70.0f, MAP_W - 70.0f);
            g.y = by;
            g.xp = gemXp;
            gGame.gems.push_back(g);
        }
        setBanner(L"[히든 보스 처치! 2배 보상] 공격력 +" + to_wstring(atkGain) +
            L", 최대 HP +" + to_wstring(maxHpGain) + L", XP젬 x" + to_wstring(gemCount) +
            L"! (힐팩 드롭률 " + to_wstring(dropPct) + L"%)", 4.0f);
    }
    else {
        int atkGain = 6;
        int maxHpGain = 10;
        int gemCount = 3;
        int gemXp = 14;
        gGame.attackBonus += atkGain;
        gGame.maxHp += maxHpGain;
        for (int i = 0; i < gemCount; i++) {
            Gem g;
            float offset = (i - (gemCount - 1) * 0.5f) * 18.0f;
            g.x = clampFloat(bx + offset, 70.0f, MAP_W - 70.0f);
            g.y = by;
            g.xp = gemXp;
            gGame.gems.push_back(g);
        }
        setBanner(L"[보스 처치!] 공격력 +" + to_wstring(atkGain) +
            L", 최대 HP +" + to_wstring(maxHpGain) + L", XP젬 x" + to_wstring(gemCount) +
            L"! (힐팩 드롭률 " + to_wstring(dropPct) + L"%)", 3.5f);
    }
}

void updateGame(float dt) {
    if (gGame.titleScreen) {
        gAudio.setBossActive(false);
        return;
    }

    if (gGame.bannerTimer > 0.0f) {
        gGame.bannerTimer -= dt;
    }

    if (gGame.gameOver) {
        gAudio.setBossActive(false);
        gGame.deathFadeAlpha = clampFloat(gGame.deathFadeAlpha + dt * 1.35f, 0.0f, 1.0f);
        return;
    }

    if (gGame.victory) {
        gAudio.setBossActive(false);
        return;
    }

    if (gGame.levelUpMenu) {
        if (gGame.menuLockTimer > 0.0f) {
            gGame.menuLockTimer -= dt;
        }
        return;
    }

    gGame.elapsedTime += dt;
    if (gGame.hitCooldown > 0.0f) gGame.hitCooldown -= dt;
    if (gGame.flashTimer > 0.0f) gGame.flashTimer -= dt;
    if (gGame.bossAlertTimer > 0.0f) {
        gGame.bossAlertTimer -= dt;
        if (gGame.bossAlertTimer < 0.0f) gGame.bossAlertTimer = 0.0f;
    }

    for (int i = (int)gGame.explosions.size() - 1; i >= 0; i--) {
        gGame.explosions[i].life -= dt;
        if (gGame.explosions[i].life <= 0.0f) {
            gGame.explosions.erase(gGame.explosions.begin() + i);
        }
    }

    for (int i = (int)gGame.damagePopups.size() - 1; i >= 0; i--) {
        gGame.damagePopups[i].y -= 36.0f * dt;
        gGame.damagePopups[i].life -= dt;
        if (gGame.damagePopups[i].life <= 0.0f) {
            gGame.damagePopups.erase(gGame.damagePopups.begin() + i);
        }
    }

    for (int i = (int)gGame.healPacks.size() - 1; i >= 0; i--) {
        gGame.healPacks[i].life -= dt;
        if (gGame.healPacks[i].life <= 0.0f) {
            gGame.healPacks.erase(gGame.healPacks.begin() + i);
        }
    }

    int sec = static_cast<int>(gGame.elapsedTime);
    if (sec >= 300 && !gGame.spawned5m) {
        gGame.spawned5m = true;
        spawnBoss(false);
    }
    if (sec >= 600 && !gGame.spawned10m) {
        gGame.spawned10m = true;
        spawnBoss(false);
    }
    if (sec >= 900 && !gGame.spawned15m) {
        gGame.spawned15m = true;
        spawnBoss(false);
    }
    if (sec >= MAX_SECONDS && !gGame.spawned20m) {
        gGame.spawned20m = true;
        gGame.finalBossSpawned = true;
        spawnBoss(true);
    }

    float moveX = 0.0f;
    float moveY = 0.0f;
    if (GetAsyncKeyState('W') & 0x8000 || GetAsyncKeyState(VK_UP) & 0x8000) moveY -= 1.0f;
    if (GetAsyncKeyState('S') & 0x8000 || GetAsyncKeyState(VK_DOWN) & 0x8000) moveY += 1.0f;
    if (GetAsyncKeyState('A') & 0x8000 || GetAsyncKeyState(VK_LEFT) & 0x8000) moveX -= 1.0f;
    if (GetAsyncKeyState('D') & 0x8000 || GetAsyncKeyState(VK_RIGHT) & 0x8000) moveX += 1.0f;

    if (moveX < -0.1f) gGame.facingLeft = true;
    else if (moveX > 0.1f) gGame.facingLeft = false;

    float moveLen2 = moveX * moveX + moveY * moveY;
    gGame.isMoving = (moveLen2 > 0.001f);
    if (gGame.isMoving) {
        float invLen = 1.0f / sqrt(moveLen2);
        gGame.px += moveX * invLen * gGame.playerSpeed * dt;
        gGame.py += moveY * invLen * gGame.playerSpeed * dt;

        gGame.walkAnimTimer += dt;
        if (gGame.walkAnimTimer >= 0.14f) {
            gGame.walkAnimTimer = 0.0f;
            gGame.walkFrame = (gGame.walkFrame + 1) % 2;
        }
        gGame.idleAnimTimer = 0.0f;
        gGame.idleFrame = 0;
        gGame.idleSwayPhase = 0.0f;
    }
    else {
        gGame.walkAnimTimer = 0.0f;
        gGame.walkFrame = 0;
        gGame.idleAnimTimer += dt;
        gGame.idleSwayPhase += dt * 3.2f;
        if (gGame.idleAnimTimer >= 0.55f) {
            gGame.idleAnimTimer = 0.0f;
            gGame.idleFrame = (gGame.idleFrame + 1) % 2;
        }
    }

    gGame.px = clampFloat(gGame.px, 65.0f, MAP_W - 65.0f);
    gGame.py = clampFloat(gGame.py, 65.0f, MAP_H - 65.0f);
    updateCamera();

    float spawnInterval = getMonsterSpawnInterval();
    gGame.spawnTimer += dt;
    if (gGame.spawnTimer >= spawnInterval) {
        gGame.spawnTimer = 0.0f;
        spawnNormalEnemy();
    }

    if (gGame.wpnLevel[WPN_SAW] > 0) {
        gGame.sawOrbitAngle += 5.2f * dt;
        syncSawRingProjectiles();
    }

    float baseIntervals[4] = { 1.15f, 1.55f, 1.25f, 1.75f };
    for (int w = 0; w < 4; w++) {
        if (w == WPN_SAW) continue;
        if (gGame.wpnLevel[w] <= 0) continue;
        gGame.wpnTimer[w] -= dt;
        if (gGame.wpnTimer[w] <= 0.0f) {
            fireWeapon(w);
            gGame.wpnTimer[w] = baseIntervals[w] * gGame.cooldownScale;
        }
    }

    float sawOrbitR = 56.0f + gGame.wpnExtraCount[WPN_SAW] * 5.0f;
    int sawDmg = 21 + gGame.attackBonus + max(0, gGame.wpnLevel[WPN_SAW] - 1) * 5;

    for (int i = 0; i < (int)gGame.projectiles.size(); i++) {
        Projectile& p = gGame.projectiles[i];
        if (p.weaponType == WPN_SAW) {
            float ang = gGame.sawOrbitAngle + p.orbitAngle;
            p.x = gGame.px + cos(ang) * sawOrbitR;
            p.y = gGame.py + sin(ang) * sawOrbitR;
            p.damage = sawDmg;
        }
        else {
            p.x += p.vx * dt;
            p.y += p.vy * dt;
            p.life -= dt;
        }
        if (p.hitCooldown > 0.0f) p.hitCooldown -= dt;

        for (int j = 0; j < (int)gGame.enemies.size(); j++) {
            float hitRange = gGame.enemies[j].drawSize * 0.45f + p.radius * 0.6f;
            if (getDistSq(p.x, p.y, gGame.enemies[j].x, gGame.enemies[j].y) < hitRange * hitRange) {
                if (p.weaponType == WPN_ROCKET) {
                    applyEnemyDamage(gGame.enemies[j], p.damage);
                    triggerRocketExplosion(p.x, p.y, p.splashRadius, p.splashDamage, j);
                    p.life = 0.0f;
                    break;
                }
                else if (!p.piercing) {
                    applyEnemyDamage(gGame.enemies[j], p.damage);
                    p.life = 0.0f;
                    break;
                }
                else if (p.hitCooldown <= 0.0f) {
                    applyEnemyDamage(gGame.enemies[j], p.damage);
                    if (p.weaponType == WPN_ORB) {
                        applyOrbSlow(gGame.enemies[j]);
                    }
                    p.hitCooldown = 0.25f;
                }
            }
        }
    }

    for (int i = (int)gGame.projectiles.size() - 1; i >= 0; i--) {
        if (gGame.projectiles[i].life <= 0.0f) {
            gGame.projectiles.erase(gGame.projectiles.begin() + i);
        }
    }

    for (int i = 0; i < (int)gGame.enemies.size(); i++) {
        Enemy& e = gGame.enemies[i];
        if (e.slowTimer > 0.0f) {
            e.slowTimer -= dt;
            if (e.slowTimer <= 0.0f) {
                e.slowTimer = 0.0f;
                e.slowFactor = 1.0f;
            }
        }

        if (e.kind == 1 || e.kind == 2) {
            e.attackTimer -= dt;
            if (e.attackTimer <= 0.0f) {
                fireBossDanmaku(e);
            }
        }

        float dx = gGame.px - e.x;
        float dy = gGame.py - e.y;

        if (dx < -0.5f) e.facingLeft = true;
        else if (dx > 0.5f) e.facingLeft = false;

        float d2 = dx * dx + dy * dy;
        float effectiveSpeed = e.speed * ((e.slowTimer > 0.0f) ? e.slowFactor : 1.0f);
        if (d2 > 0.0001f) {
            float invLen = 1.0f / sqrt(d2);
            e.x += dx * invLen * effectiveSpeed * dt;
            e.y += dy * invLen * effectiveSpeed * dt;
        }

        float touchDist = e.drawSize * 0.42f + 14.0f;
        if (d2 < touchDist * touchDist) {
            damagePlayer(e.contactDamage);
        }
    }

    for (int i = (int)gGame.enemyProjectiles.size() - 1; i >= 0; i--) {
        EnemyProjectile& ep = gGame.enemyProjectiles[i];
        ep.x += ep.vx * dt;
        ep.y += ep.vy * dt;
        ep.life -= dt;

        bool outOfWorld = (ep.x < -40.0f || ep.x > MAP_W + 40.0f || ep.y < -40.0f || ep.y > MAP_H + 40.0f);
        if (ep.life <= 0.0f || outOfWorld) {
            gGame.enemyProjectiles.erase(gGame.enemyProjectiles.begin() + i);
            continue;
        }

        float hitR = ep.radius + 11.0f;
        if (getDistSq(gGame.px, gGame.py, ep.x, ep.y) < hitR * hitR) {
            damagePlayer(ep.damage);
            gGame.enemyProjectiles.erase(gGame.enemyProjectiles.begin() + i);
        }
    }

    bool enemyRemoved = false;
    for (int i = (int)gGame.enemies.size() - 1; i >= 0; i--) {
        if (gGame.enemies[i].hp <= 0) {
            int kind = gGame.enemies[i].kind;
            bool wasFinalBoss = gGame.enemies[i].isFinalBoss;
            float ex = gGame.enemies[i].x;
            float ey = gGame.enemies[i].y;
            gGame.kills++;
            gGame.enemies.erase(gGame.enemies.begin() + i);
            enemyRemoved = true;

            if (kind == 1 || kind == 2) {
                giveBossReward(kind, ex, ey);
                if (wasFinalBoss) {
                    syncBossBgmState();
                    gGame.victory = true;
                    return;
                }
            }
            else {
                Gem g;
                g.x = ex;
                g.y = ey;
                g.xp = 9;
                gGame.gems.push_back(g);

                float roll = static_cast<float>(rand()) / static_cast<float>(RAND_MAX);
                if (roll < getHealDropChance()) {
                    HealPack hpItem;
                    hpItem.x = ex + 12.0f;
                    hpItem.y = ey;
                    hpItem.healAmount = 25;
                    hpItem.life = 18.0f;
                    gGame.healPacks.push_back(hpItem);
                }
            }
        }
    }
    if (enemyRemoved) {
        syncBossBgmState();
    }

    for (int i = (int)gGame.healPacks.size() - 1; i >= 0; i--) {
        float d2 = getDistSq(gGame.px, gGame.py, gGame.healPacks[i].x, gGame.healPacks[i].y);
        if (d2 < 28.0f * 28.0f) {
            int beforeHp = gGame.hp;
            gGame.hp = min(gGame.maxHp, gGame.hp + gGame.healPacks[i].healAmount);
            int healed = gGame.hp - beforeHp;
            setBanner(L"힐팩 획득! HP +" + to_wstring(healed) + L" 회복", 2.2f);
            gGame.healPacks.erase(gGame.healPacks.begin() + i);
        }
    }

    const float gemMagnetRadius = 95.0f * 1.30f;
    const float gemPickupRadius = 24.0f * 1.30f;
    for (int i = (int)gGame.gems.size() - 1; i >= 0; i--) {
        float dx = gGame.px - gGame.gems[i].x;
        float dy = gGame.py - gGame.gems[i].y;
        float d2 = dx * dx + dy * dy;
        if (d2 < gemMagnetRadius * gemMagnetRadius && d2 > 1.0f) {
            float invLen = 1.0f / sqrt(d2);
            gGame.gems[i].x += dx * invLen * 230.0f * dt;
            gGame.gems[i].y += dy * invLen * 230.0f * dt;
        }
        if (d2 < gemPickupRadius * gemPickupRadius) {
            gGame.xp += gGame.gems[i].xp;
            gGame.gems.erase(gGame.gems.begin() + i);
        }
    }

    if (!gGame.levelUpMenu && gGame.xp >= gGame.nextXp) {
        gGame.xp -= gGame.nextXp;
        openLevelUpMenu();
    }
}

void renderGame(HDC hdc) {
    SpriteCache& c = gGame.cache;
    Graphics& g = *c.backGraphics;
    const float vw = static_cast<float>(DEFAULT_WIN_W);
    const float vh = static_cast<float>(DEFAULT_WIN_H);

    if (c.mapImg) {
        g.DrawImage(
            c.mapImg,
            Rect(0, 0, DEFAULT_WIN_W, DEFAULT_WIN_H),
            static_cast<int>(gGame.camX),
            static_cast<int>(gGame.camY),
            DEFAULT_WIN_W,
            DEFAULT_WIN_H,
            UnitPixel
        );
    }
    else {
        g.Clear(Color(255, 18, 22, 38));
    }

    float altarScreenX = MAP_W * 0.5f - gGame.camX;
    float altarScreenY = MAP_H * 0.5f - gGame.camY;
    if (altarScreenX > -120.0f && altarScreenX < vw + 120.0f &&
        altarScreenY > -120.0f && altarScreenY < vh + 120.0f) {
        g.DrawEllipse(c.altarPen, altarScreenX - 58.0f, altarScreenY - 34.0f, 116.0f, 68.0f);
    }

    for (int i = 0; i < (int)gGame.gems.size(); i++) {
        float sx = gGame.gems[i].x - gGame.camX;
        float sy = gGame.gems[i].y - gGame.camY;
        if (sx < -20.0f || sx > vw + 20.0f || sy < -20.0f || sy > vh + 20.0f) continue;
        g.FillEllipse(c.gemBrush, sx - 5.0f, sy - 5.0f, 10.0f, 10.0f);
    }

    for (int i = 0; i < (int)gGame.healPacks.size(); i++) {
        float sx = gGame.healPacks[i].x - gGame.camX;
        float sy = gGame.healPacks[i].y - gGame.camY;
        if (sx < -30.0f || sx > vw + 30.0f || sy < -30.0f || sy > vh + 30.0f) continue;
        if (c.healPackImg) {
            g.DrawImage(c.healPackImg, sx - 14.0f, sy - 14.0f, 28.0f, 28.0f);
        }
        else {
            g.FillRectangle(c.healFallbackBrush, sx - 9.0f, sy - 9.0f, 18.0f, 18.0f);
        }
    }

    for (int i = 0; i < (int)gGame.projectiles.size(); i++) {
        const Projectile& p = gGame.projectiles[i];
        float sx = p.x - gGame.camX;
        float sy = p.y - gGame.camY;
        if (sx < -40.0f || sx > vw + 40.0f || sy < -40.0f || sy > vh + 40.0f) continue;

        Bitmap* wImg = (p.weaponType >= 0 && p.weaponType < 4) ? c.weaponImg[p.weaponType] : nullptr;
        if (wImg) {
            float sz = static_cast<float>(p.radius * 2);
            g.DrawImage(wImg, sx - p.radius, sy - p.radius, sz, sz);
        }
    }

    for (int i = 0; i < (int)gGame.enemies.size(); i++) {
        const Enemy& e = gGame.enemies[i];
        float sx = e.x - gGame.camX;
        float sy = e.y - gGame.camY;
        float sz = static_cast<float>(e.drawSize);
        float half = sz * 0.5f;
        if (sx < -half - 20.0f || sx > vw + half + 20.0f ||
            sy < -half - 20.0f || sy > vh + half + 20.0f) continue;

        Bitmap* spr = nullptr;
        if (e.kind == 2 && c.hiddenBossImg) {
            spr = c.hiddenBossImg;
        }
        else if (e.kind == 1 || e.kind == 2) {
            spr = c.bossImg[e.bossIndex % 4];
        }
        else {
            spr = c.monsterCell[e.sheetRow % SHEET_ROWS][e.sheetCol % SHEET_COLS];
        }

        if (spr) {
            RectF dstRect = e.facingLeft
                ? RectF(sx - half, sy - half, sz, sz)
                : RectF(sx + half, sy - half, -sz, sz);
            g.DrawImage(spr, dstRect);
        }

        if (e.kind == 1 || e.kind == 2) {
            float ratio = clampFloat(static_cast<float>(e.hp) / e.maxHp, 0.0f, 1.0f);
            SolidBrush* barFg = (e.kind == 2) ? c.boss2Brush : c.boss1Brush;
            g.FillRectangle(c.barBgBrush, sx - 40.0f, sy - half - 11.0f, 80.0f, 7.0f);
            g.FillRectangle(barFg, sx - 40.0f, sy - half - 11.0f, 80.0f * ratio, 7.0f);
        }
    }

    for (int i = 0; i < (int)gGame.explosions.size(); i++) {
        const ExplosionEffect& fx = gGame.explosions[i];
        float sx = fx.x - gGame.camX;
        float sy = fx.y - gGame.camY;
        float progress = 1.0f - clampFloat(fx.life / fx.maxLife, 0.0f, 1.0f);
        float curR = fx.radius * (0.45f + 0.55f * progress);
        if (sx < -curR - 20.0f || sx > vw + curR + 20.0f ||
            sy < -curR - 20.0f || sy > vh + curR + 20.0f) continue;

        if (c.rocketExplosionImg) {
            g.DrawImage(c.rocketExplosionImg, sx - curR, sy - curR, curR * 2.0f, curR * 2.0f);
        }
        else {
            g.FillEllipse(c.expFallbackBrush, sx - curR, sy - curR, curR * 2.0f, curR * 2.0f);
        }
    }

    for (int i = 0; i < (int)gGame.enemyProjectiles.size(); i++) {
        const EnemyProjectile& ep = gGame.enemyProjectiles[i];
        float sx = ep.x - gGame.camX;
        float sy = ep.y - gGame.camY;
        if (sx < -24.0f || sx > vw + 24.0f || sy < -24.0f || sy > vh + 24.0f) continue;

        float outerR = ep.radius;
        float innerR = ep.radius * 0.48f;
        SolidBrush* outerBrush = ep.isHiddenDanmaku ? c.hiddenDanmakuOuterBrush : c.danmakuOuterBrush;
        SolidBrush* coreBrush = ep.isHiddenDanmaku ? c.hiddenDanmakuCoreBrush : c.danmakuCoreBrush;
        g.FillEllipse(outerBrush, sx - outerR, sy - outerR, outerR * 2.0f, outerR * 2.0f);
        g.FillEllipse(coreBrush, sx - innerR, sy - innerR, innerR * 2.0f, innerR * 2.0f);
    }

    float playerScreenX = gGame.px - gGame.camX;
    float playerScreenY = gGame.py - gGame.camY;
    Bitmap* playerSpr = nullptr;
    float swayOffsetX = 0.0f;
    float swayOffsetY = 0.0f;

    if (gGame.isMoving) {
        playerSpr = c.playerWalkImg[gGame.walkFrame % 2];
        if (!playerSpr) playerSpr = c.playerIdleImg[0];
    }
    else {
        playerSpr = c.playerIdleImg[gGame.idleFrame % 2];
        if (!playerSpr) playerSpr = c.playerWalkImg[0];
        swayOffsetX = sin(gGame.idleSwayPhase) * 2.0f;
        swayOffsetY = abs(cos(gGame.idleSwayPhase * 0.5f)) * -2.0f;
    }

    if (playerSpr) {
        float drawW = 48.0f;
        float drawH = 56.0f;
        float cx = playerScreenX + swayOffsetX;
        float cy = playerScreenY + swayOffsetY;
        RectF playerDst = gGame.facingLeft
            ? RectF(cx + drawW * 0.5f, cy - drawH * 0.5f, -drawW, drawH)
            : RectF(cx - drawW * 0.5f, cy - drawH * 0.5f, drawW, drawH);
        g.DrawImage(playerSpr, playerDst);
    }

    for (int i = 0; i < (int)gGame.damagePopups.size(); i++) {
        const DamagePopup& dp = gGame.damagePopups[i];
        float sx = dp.x - gGame.camX;
        float sy = dp.y - gGame.camY;
        if (sx < -40.0f || sx > vw + 40.0f || sy < -30.0f || sy > vh + 30.0f) continue;

        wstring dmgText = to_wstring(dp.amount);
        g.DrawString(dmgText.c_str(), -1, c.damageFont, PointF(sx + 1.0f, sy + 1.0f), c.alertShadowBrush);
        g.DrawString(dmgText.c_str(), -1, c.damageFont, PointF(sx, sy), c.whiteBrush);
    }

    if (gGame.flashTimer > 0.0f) {
        g.FillRectangle(c.hitFlashBrush, 0.0f, 0.0f, vw, vh);
    }

    g.FillRectangle(c.hudBgBrush, 0.0f, 0.0f, vw, 34.0f);

    int totalSec = static_cast<int>(gGame.elapsedTime);
    int mm = totalSec / 60;
    int ss = totalSec % 60;
    int healPct = static_cast<int>(round(getHealDropChance() * 100.0f));
    wstring wHud =
        L"TIME " + to_wstring(mm) + L":" + (ss < 10 ? L"0" : L"") + to_wstring(ss) + L"/20:00" +
        L"  |  LV." + to_wstring(gGame.level) +
        L"  XP " + to_wstring(gGame.xp) + L"/" + to_wstring(gGame.nextXp) +
        L"  HP " + to_wstring(gGame.hp) + L"/" + to_wstring(gGame.maxHp) +
        L"  ATK+" + to_wstring(gGame.attackBonus) +
        L"  HEAL " + to_wstring(healPct) + L"%" +
        (gGame.isFullscreen ? L"  [FULLSCREEN]" : L"  [Alt+Enter]");

    g.DrawString(wHud.c_str(), -1, c.hudFont, PointF(14.0f, 8.0f), c.whiteBrush);

    if (gGame.bannerTimer > 0.0f && !gGame.levelUpMenu && !gGame.gameOver && !gGame.titleScreen) {
        g.DrawString(gGame.statusBanner.c_str(), -1, c.descFont, PointF(14.0f, 40.0f), c.accentBrush);
    }

    if (gGame.bossAlertTimer > 0.0f && !gGame.levelUpMenu && !gGame.gameOver && !gGame.victory && !gGame.titleScreen) {
        const wchar_t* alertText = L"WARNING! BOSS SPAWNED!";
        g.DrawString(alertText, -1, c.alertFont, PointF(282.0f, 112.0f), c.alertShadowBrush);
        g.DrawString(alertText, -1, c.alertFont, PointF(280.0f, 110.0f), c.bossAlertBrush);
    }

    if (gGame.titleScreen) {
        SolidBrush titleBgBrush(Color(255, 0, 0, 0));
        SolidBrush startBtnFill(Color(255, 28, 22, 46));
        Pen startBtnBorder(Color(255, 215, 110, 255), 2.4f);

        g.FillRectangle(&titleBgBrush, 0.0f, 0.0f, vw, vh);

        if (c.titleArtImg) {
            float artH = 225.0f;
            float aspect = static_cast<float>(c.titleArtImg->GetWidth()) / max(1.0f, static_cast<float>(c.titleArtImg->GetHeight()));
            float artW = artH * aspect;
            float artX = (vw - artW) * 0.5f;
            float artY = 58.0f;
            g.SetInterpolationMode(InterpolationModeNearestNeighbor);
            g.DrawImage(c.titleArtImg, RectF(artX, artY, artW, artH));
        }

        StringFormat centerFmt;
        centerFmt.SetAlignment(StringAlignmentCenter);
        centerFmt.SetLineAlignment(StringAlignmentCenter);

        RectF titleRect(0.0f, 298.0f, vw, 68.0f);
        g.DrawString(L"니아의 버그 사냥", -1, c.bigFont, titleRect, &centerFmt, c.whiteBrush);

        g.FillRectangle(&startBtnFill, BTN_START_RECT);
        g.DrawRectangle(&startBtnBorder, BTN_START_RECT);
        g.DrawString(L"시작", -1, c.titleFont, BTN_START_RECT, &centerFmt, c.accentBrush);
    }
    else if (gGame.levelUpMenu && !gGame.choices.empty() && !gGame.gameOver) {
        g.FillRectangle(c.dimBrush, 0.0f, 0.0f, vw, vh);

        wstring header = L"LEVEL UP! (LV." + to_wstring(gGame.level) + L") - [1~4] 키 또는 클릭으로 선택";
        g.DrawString(header.c_str(), -1, c.titleFont, PointF(145.0f, 52.0f), c.accentBrush);

        for (int i = 0; i < (int)gGame.choices.size(); i++) {
            float boxY = 105.0f + i * 92.0f;
            g.FillRectangle(c.cardBgBrush, 140.0f, boxY, 744.0f, 78.0f);
            g.DrawRectangle(c.cardBorderPen, 140.0f, boxY, 744.0f, 78.0f);

            g.DrawString(gGame.choices[i].title.c_str(), -1, c.itemFont, PointF(162.0f, boxY + 11.0f), c.whiteBrush);
            g.DrawString(gGame.choices[i].desc.c_str(), -1, c.descFont, PointF(162.0f, boxY + 42.0f), c.subBrush);
        }
    }
    else if (gGame.gameOver) {
        BYTE fadeByte = static_cast<BYTE>(clampFloat(gGame.deathFadeAlpha * 255.0f, 0.0f, 255.0f));
        SolidBrush blackoutBrush(Color(fadeByte, 0, 0, 0));
        g.FillRectangle(&blackoutBrush, 0.0f, 0.0f, vw, vh);

        if (gGame.deathFadeAlpha >= 0.45f) {
            BYTE uiAlpha = static_cast<BYTE>(clampFloat(((gGame.deathFadeAlpha - 0.45f) / 0.55f) * 255.0f, 0.0f, 255.0f));
            SolidBrush overTitleBrush(Color(uiAlpha, 255, 70, 90));
            SolidBrush statsBrush(Color(uiAlpha, 220, 225, 235));
            SolidBrush btnFillBrush(Color(uiAlpha, 30, 36, 56));
            SolidBrush btnTextBrush(Color(uiAlpha, 250, 252, 255));
            Pen restartPen(Color(uiAlpha, 215, 110, 255), 2.2f);
            Pen giveUpPen(Color(uiAlpha, 255, 95, 155), 2.2f);

            const wchar_t* endTitle = L"GAME OVER";
            g.DrawString(endTitle, -1, c.bigFont, PointF(398.0f, 170.0f), &overTitleBrush);

            wstring statLine =
                L"생존 시간 " + to_wstring(mm) + L":" + (ss < 10 ? L"0" : L"") + to_wstring(ss) +
                L"  |  도달 LV." + to_wstring(gGame.level) +
                L"  |  처치 " + to_wstring(gGame.kills);
            g.DrawString(statLine.c_str(), -1, c.itemFont, PointF(325.0f, 238.0f), &statsBrush);

            g.FillRectangle(&btnFillBrush, BTN_RESTART_RECT);
            g.DrawRectangle(&restartPen, BTN_RESTART_RECT);
            g.DrawString(L"재시작", -1, c.titleFont, PointF(365.0f, BTN_RESTART_RECT.Y + 11.0f), &btnTextBrush);

            g.FillRectangle(&btnFillBrush, BTN_GIVEUP_RECT);
            g.DrawRectangle(&giveUpPen, BTN_GIVEUP_RECT);
            g.DrawString(L"게임 포기", -1, c.titleFont, PointF(572.0f, BTN_GIVEUP_RECT.Y + 11.0f), &btnTextBrush);
        }
    }
    else if (gGame.victory) {
        g.FillRectangle(c.dimBrush, 0.0f, 0.0f, vw, vh);
        wstring endTitle = L"20:00 SURVIVED - VICTORY!";
        g.DrawString(endTitle.c_str(), -1, c.bigFont, PointF(230.0f, 250.0f), c.whiteBrush);
    }

    Graphics screenG(hdc);
    screenG.SetCompositingMode(CompositingModeSourceCopy);
    screenG.SetInterpolationMode(InterpolationModeBilinear);
    screenG.DrawImage(c.backBuffer, 0, 0, gGame.viewW, gGame.viewH);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_SYSKEYDOWN && wParam == VK_RETURN) {
        toggleFullscreen(hwnd);
        return 0;
    }
    if (msg == WM_KEYDOWN && wParam == VK_F11) {
        toggleFullscreen(hwnd);
        return 0;
    }
    if (msg == WM_KEYDOWN && gGame.titleScreen && (wParam == VK_RETURN || wParam == VK_SPACE)) {
        startGameFromTitle();
        return 0;
    }
    if (msg == WM_SIZE) {
        int w = LOWORD(lParam);
        int h = HIWORD(lParam);
        if (w > 0 && h > 0) {
            gGame.viewW = w;
            gGame.viewH = h;
        }
        return 0;
    }
    if (msg == WM_CHAR && gGame.levelUpMenu && gGame.menuLockTimer <= 0.0f && !gGame.gameOver && !gGame.titleScreen) {
        int maxKey = L'0' + static_cast<int>(gGame.choices.size());
        if (wParam >= L'1' && static_cast<int>(wParam) <= maxKey) {
            applyChoice(static_cast<int>(wParam - L'1'));
        }
        return 0;
    }
    if (msg == WM_LBUTTONDOWN) {
        float rawX = static_cast<float>(LOWORD(lParam));
        float rawY = static_cast<float>(HIWORD(lParam));
        float mx = rawX * (static_cast<float>(DEFAULT_WIN_W) / max(1, gGame.viewW));
        float my = rawY * (static_cast<float>(DEFAULT_WIN_H) / max(1, gGame.viewH));

        if (gGame.titleScreen) {
            if (isPointInRectF(BTN_START_RECT, mx, my)) {
                startGameFromTitle();
            }
            return 0;
        }

        if (gGame.gameOver && gGame.deathFadeAlpha >= 0.45f) {
            if (isPointInRectF(BTN_RESTART_RECT, mx, my)) {
                resetGameForRestart();
                return 0;
            }
            if (isPointInRectF(BTN_GIVEUP_RECT, mx, my)) {
                triggerGiveUp(hwnd);
                return 0;
            }
            return 0;
        }

        if (gGame.levelUpMenu && gGame.menuLockTimer <= 0.0f) {
            if (mx >= 140 && mx <= 884) {
                for (int i = 0; i < (int)gGame.choices.size(); i++) {
                    int boxY = 105 + i * 92;
                    if (my >= boxY && my <= boxY + 78) {
                        applyChoice(i);
                        break;
                    }
                }
            }
            return 0;
        }
    }
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        if (gGame.cache.backBuffer) {
            Graphics screenG(hdc);
            screenG.SetCompositingMode(CompositingModeSourceCopy);
            screenG.SetInterpolationMode(InterpolationModeBilinear);
            screenG.DrawImage(gGame.cache.backBuffer, 0, 0, gGame.viewW, gGame.viewH);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    if (msg == WM_DESTROY) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProc(hwnd, msg, wParam, lParam);
}

int main() {
    srand(static_cast<unsigned int>(time(nullptr)));

    GdiplusStartupInput gdiplusStartupInput;
    ULONG_PTR gdiplusToken = 0;
    GdiplusStartup(&gdiplusToken, &gdiplusStartupInput, nullptr);

    initCache();
    gAudio.init();

    WNDCLASSW wc = {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"CyberSurvivorWnd";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(
        0,
        wc.lpszClassName,
        L"니아의 버그 사냥",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT,
        DEFAULT_WIN_W + 16, DEFAULT_WIN_H + 39,
        nullptr, nullptr, wc.hInstance, nullptr
    );

    ShowWindow(hwnd, SW_SHOW);

    LARGE_INTEGER freq, prevTime;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&prevTime);

    MSG msg = {};
    while (msg.message != WM_QUIT) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) break;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (msg.message == WM_QUIT) break;

        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        float dt = static_cast<float>(now.QuadPart - prevTime.QuadPart) / static_cast<float>(freq.QuadPart);

        if (dt >= (1.0f / 60.0f)) {
            prevTime = now;
            if (dt > 0.033f) dt = 0.033f;

            updateGame(dt);

            HDC hdc = GetDC(hwnd);
            if (hdc) {
                renderGame(hdc);
                ReleaseDC(hwnd, hdc);
            }
        }
        else {
            Sleep(1);
        }
    }

    gAudio.shutdown();
    destroyCache();
    GdiplusShutdown(gdiplusToken);
    return 0;
}