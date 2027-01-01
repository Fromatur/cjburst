// CJ Burst - plugin AML untuk GTA SA 2.10 ARM64
// Bunuh 20 NPC, lalu tekan tombol: 30 detik kebal, damage 4x, gerak cepat, layar merah.
#include <mod/amlmod.h>
#include <mod/logger.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <SLES/OpenSLES.h>
#include <SLES/OpenSLES_Android.h>
#include <fcntl.h>
#include <unistd.h>
#include "ikon.h"
#include <sys/stat.h>
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include "stb_image.h"

MYMOD(id.cjburst, CJBurst, 1.0, Saya)

// ===== nilai bawaan, bisa diubah di setting.ini =====
static uint32_t DURASI_MS  = 30000;
static float    KALI_DAMAGE = 4.0f;
static float    GETAR       = 0.08f;   // 0 = tanpa getar

// ===== offset dari libGTASA.so ARM64 =====
#define OFF_PHYSFLAGS 100
#define OFF_HEALTH    1708
#define OFF_MAXHEALTH 1712
#define OFF_ARMOUR    1716
// kebal peluru, api, tabrakan, pukulan, ledakan
static const uint32_t KEBAL = (1u<<18)|(1u<<19)|(1u<<20)|(1u<<21)|(1u<<23);

template<class T> static T& Field(void* p, int off) { return *(T*)((char*)p + off); }

struct CRect { float left, top, right, bottom; };
struct CRGBA { uint8_t r, g, b, a; };
struct CVector { float x, y, z; };
struct Calc { void* pelaku; float damage; };

static void* (*FindPlayerPed)(int);
static CVector (*FindPlayerCoors)(int);
static void (*ResetSprint)(void*);
static void (*DrawRect)(const CRect&, const CRGBA&);
static void (*CamShake)(void*, float, float, float, float);
static uint32_t* gameTime;
static char* rsGlobal;
static void* theCamera;

static bool aktif = false;
static bool ditekan = false;

// ===== posisi tombol (pecahan layar: 0.0 - 1.0) =====
static float TOMBOL_X = 0.04f, TOMBOL_Y = 0.45f, TOMBOL_UKURAN = 0.12f;

// warna efek layar, kekuatannya (0-255), dan lama denyut
static float MERAH = 200, HIJAU = 20, BIRU = 0, TEBAL = 80, DENYUT_MS = 800, BAR = 1, DURASI_DETIK = 30;

// syarat kill, kecepatan gerak CJ, sembunyikan tombol saat misi
static float BUTUH_KILL = 20, CEPAT = 1.5f, SEMBUNYI_MISI = 1;
static int jumlahKill = 0;
static void* korbanTerakhir[32];
static int urutKorban = 0;

static bool (*SedangMisi)();
static void* (*FindPlayerVehicle)(int, bool);
static bool* cutsceneJalan;

static bool TombolSembunyi()
{
    if (*cutsceneJalan || Field<uint8_t>(theCamera, 67) /* layar sinema */) return true;
    return SEMBUNYI_MISI > 0 && SedangMisi();
}

static float Isi() // 0.0 - 1.0
{
    if (BUTUH_KILL < 1 || jumlahKill >= BUTUH_KILL) return 1.0f;
    return jumlahKill / BUTUH_KILL;
}

static CRect KotakTombol()
{
    float w = (float)*(int*)(rsGlobal + 8);
    float h = (float)*(int*)(rsGlobal + 12);
    float x = w * TOMBOL_X, y = h * TOMBOL_Y, u = h * TOMBOL_UKURAN;
    return { x, y, x + u, y + u };
}

DECL_HOOKv(Sentuh, int jenis, int jari, int x, int y)
{
    if (jenis == 2 && rsGlobal && !TombolSembunyi()) { // jari menekan layar
        CRect k = KotakTombol();
        if (x >= k.left && x <= k.right && y >= k.top && y <= k.bottom) ditekan = true;
    }
    Sentuh(jenis, jari, x, y);
}
static void* pemain = nullptr;
static uint32_t mulai = 0, flagLama = 0;

// ===== suara & ikon (file di files/frmod/) =====
enum { S_AKTIF, S_MUSIK, S_HABIS, S_JUMLAH };
static SLEngineItf mesin;
static SLObjectItf mixer;
static SLPlayItf pemutar[S_JUMLAH];

static void MuatSatu(int i, const char* folder, const char* nama, bool ulang)
{
    char file[512];
    const char* jenis[] = { "mp3", "ogg", "wav" };
    FILE* f = nullptr;
    for (int n = 0; n < 3 && !f; n++) {
        snprintf(file, sizeof(file), "%s%s.%s", folder, nama, jenis[n]);
        f = fopen(file, "rb");
    }
    if (!f) { logger->Error("Suara %s tidak ada di %s", nama, folder); return; }
    fclose(f);
    // dibuka oleh game sendiri: pemutar Android tidak boleh membaca Android/data
    int fd = open(file, O_RDONLY);
    if (fd < 0) return;

    SLDataLocator_AndroidFD lokasi = { SL_DATALOCATOR_ANDROIDFD, fd, 0, SL_DATALOCATOR_ANDROIDFD_USE_FILE_SIZE };
    SLDataFormat_MIME format = { SL_DATAFORMAT_MIME, nullptr, SL_CONTAINERTYPE_UNSPECIFIED };
    SLDataSource sumber = { &lokasi, &format };
    SLDataLocator_OutputMix keluar = { SL_DATALOCATOR_OUTPUTMIX, mixer };
    SLDataSink tujuan = { &keluar, nullptr };
    const SLInterfaceID id[] = { SL_IID_SEEK };
    const SLboolean wajib[] = { SL_BOOLEAN_TRUE };

    SLObjectItf obj;
    if ((*mesin)->CreateAudioPlayer(mesin, &obj, &sumber, &tujuan, 1, id, wajib) != SL_RESULT_SUCCESS) return;
    if ((*obj)->Realize(obj, SL_BOOLEAN_FALSE) != SL_RESULT_SUCCESS) { (*obj)->Destroy(obj); return; }
    SLSeekItf cari;
    if (ulang && (*obj)->GetInterface(obj, SL_IID_SEEK, &cari) == SL_RESULT_SUCCESS)
        (*cari)->SetLoop(cari, SL_BOOLEAN_TRUE, 0, SL_TIME_UNKNOWN);
    (*obj)->GetInterface(obj, SL_IID_PLAY, &pemutar[i]);
}

// ikon custom: files/frmod/ikon.png (diperkecil jadi 48x48)
#define SISI 48
struct Garis { uint8_t x, y, n; CRGBA warna; };
static Garis ikonCustom[SISI * SISI];
static int jumlahGaris = 0;

static void MuatIkon(const char* folder)
{
    char file[512];
    snprintf(file, sizeof(file), "%sikon.png", folder);
    int w, h, k;
    uint8_t* data = stbi_load(file, &w, &h, &k, 4);
    if (!data) return; // pakai ikon bawaan

    for (int y = 0; y < SISI; y++) {
        for (int x = 0; x < SISI; x++) {
            uint8_t* p = data + ((y * h / SISI) * w + (x * w / SISI)) * 4;
            if (p[3] < 40) continue; // transparan
            CRGBA c = { (uint8_t)(p[0] & 0xF0), (uint8_t)(p[1] & 0xF0), (uint8_t)(p[2] & 0xF0), (uint8_t)(p[3] & 0xF0) };
            if (jumlahGaris) {
                Garis& g = ikonCustom[jumlahGaris - 1];
                if (g.y == y && g.x + g.n == x && !memcmp(&g.warna, &c, 4)) { g.n++; continue; }
            }
            ikonCustom[jumlahGaris++] = { (uint8_t)x, (uint8_t)y, 1, c };
        }
    }
    stbi_image_free(data);
}

static void MuatSetting(const char* folder)
{
    struct { const char* nama; float* nilai; float min, maks; } daftar[] = {
        { "durasi", &DURASI_DETIK, 1, 600 }, { "damage", &KALI_DAMAGE, 1, 100 },
        { "getar", &GETAR, 0, 1 }, { "merah", &MERAH, 0, 255 }, { "hijau", &HIJAU, 0, 255 },
        { "biru", &BIRU, 0, 255 }, { "tebal", &TEBAL, 0, 255 }, { "denyut", &DENYUT_MS, 100, 10000 },
        { "bar", &BAR, 0, 1 }, { "butuh_kill", &BUTUH_KILL, 0, 1000 }, { "cepat", &CEPAT, 1, 2.5f },
        { "sembunyi_misi", &SEMBUNYI_MISI, 0, 1 }, { "tombol_x", &TOMBOL_X, 0, 1 }, { "tombol_y", &TOMBOL_Y, 0, 1 },
        { "tombol_ukuran", &TOMBOL_UKURAN, 0.03f, 0.5f } };

    char file[512], baris[128], nama[32];
    snprintf(file, sizeof(file), "%ssetting.ini", folder);
    FILE* f = fopen(file, "r");
    if (!f) return;
    float v;
    while (fgets(baris, sizeof(baris), f)) {
        if (sscanf(baris, " %31[a-z_] = %f", nama, &v) != 2) continue;
        for (auto& d : daftar)
            if (!strcmp(nama, d.nama)) *d.nilai = v < d.min ? d.min : v > d.maks ? d.maks : v;
    }
    fclose(f);
    DURASI_MS = (uint32_t)(DURASI_DETIK * 1000);
}

static void MuatFile()
{
    static bool sudah = false;
    if (sudah) return;
    sudah = true;

    char paket[256] = {0};
    FILE* f = fopen("/proc/self/cmdline", "rb");
    if (!f) return;
    fread(paket, 1, sizeof(paket) - 1, f);
    fclose(f);
    char* titik = strchr(paket, ':');
    if (titik) *titik = 0;

    char folder[400];
    snprintf(folder, sizeof(folder), "/storage/emulated/0/Android/data/%s/files/frmod/", paket);
    mkdir(folder, 0775); // dibuat otomatis kalau belum ada
    MuatIkon(folder);
    MuatSetting(folder);

    SLObjectItf obj;
    if (slCreateEngine(&obj, 0, nullptr, 0, nullptr, nullptr) != SL_RESULT_SUCCESS) return;
    (*obj)->Realize(obj, SL_BOOLEAN_FALSE);
    (*obj)->GetInterface(obj, SL_IID_ENGINE, &mesin);
    if ((*mesin)->CreateOutputMix(mesin, &mixer, 0, nullptr, nullptr) != SL_RESULT_SUCCESS) return;
    (*mixer)->Realize(mixer, SL_BOOLEAN_FALSE);

    MuatSatu(S_AKTIF, folder, "aktif", false);
    MuatSatu(S_MUSIK, folder, "musik", true);
    MuatSatu(S_HABIS, folder, "habis", false);
}

static void Stop(int i)
{
    if (pemutar[i]) (*pemutar[i])->SetPlayState(pemutar[i], SL_PLAYSTATE_STOPPED);
}

static void Putar(int i)
{
    Stop(i);
    if (pemutar[i]) (*pemutar[i])->SetPlayState(pemutar[i], SL_PLAYSTATE_PLAYING);
}

static void Selesai(void* ped)
{
    if (ped && ped == pemain) {
        uint32_t& f = Field<uint32_t>(ped, OFF_PHYSFLAGS);
        f = (f & ~KEBAL) | (flagLama & KEBAL);
    }
    aktif = false;
    pemain = nullptr;
    Stop(S_MUSIK);
    Putar(S_HABIS);
}

DECL_HOOKv(GameProcess)
{
    GameProcess();
    MuatFile();
    void* ped = FindPlayerPed(-1);
    if (!ped) { aktif = false; ditekan = false; Stop(S_MUSIK); return; }

    bool tap = ditekan;
    ditekan = false;

    if (!aktif) {
        if (!tap || TombolSembunyi() || Isi() < 1.0f || Field<float>(ped, OFF_HEALTH) <= 0.0f) return;
        jumlahKill = 0;
        aktif = true;
        pemain = ped;
        mulai = *gameTime;
        flagLama = Field<uint32_t>(ped, OFF_PHYSFLAGS);
        Putar(S_AKTIF);
        Putar(S_MUSIK);
    }

    // mati/ganti save/waktu habis
    if (ped != pemain || *gameTime - mulai >= DURASI_MS) { Selesai(ped); return; }

    Field<uint32_t>(ped, OFF_PHYSFLAGS) |= KEBAL;
    Field<float>(ped, OFF_HEALTH) = Field<float>(ped, OFF_MAXHEALTH);
    Field<float>(ped, OFF_ARMOUR) = 100.0f;
    ResetSprint(ped);

    if (GETAR > 0.0f) {
        CVector p = FindPlayerCoors(-1);
        CamShake(theCamera, GETAR, p.x, p.y, p.z);
    }
}

DECL_HOOK(bool, ComputeDamage, Calc* self, void* korban, void* hasil, bool ngomong)
{
    void* cj = FindPlayerPed(-1);
    if (aktif) {
        if (korban == pemain) self->damage = 0.0f;
        else if (self->pelaku == pemain) self->damage *= KALI_DAMAGE;
    }

    bool hidupSebelum = korban && Field<float>(korban, OFF_HEALTH) > 0.0f;
    bool r = ComputeDamage(self, korban, hasil, ngomong);

    // hitung NPC yang dibunuh CJ (termasuk ditabrak), tidak dihitung saat Burst
    if (!aktif && cj && korban != cj && hidupSebelum && self->pelaku &&
        (self->pelaku == cj || self->pelaku == FindPlayerVehicle(-1, false)) &&
        Field<uint8_t>(hasil, 8) /* m_bKilled */) {
        for (void* k : korbanTerakhir) if (k == korban) return r;
        korbanTerakhir[urutKorban++ % 32] = korban;
        jumlahKill++;
    }
    return r;
}

// percepat animasi CJ saja, dunia tetap normal
DECL_HOOKv(UpdateAnim, void* clump, float waktu, bool layar)
{
    if (aktif && pemain && clump == Field<void*>(pemain, 32)) waktu *= CEPAT;
    UpdateAnim(clump, waktu, layar);
}

DECL_HOOKv(HudDraw)
{
    HudDraw();

    if (aktif) {
        float w = (float)*(int*)(rsGlobal + 8);
        float h = (float)*(int*)(rsGlobal + 12);
        uint32_t t = *gameTime - mulai;
        uint32_t periode = (uint32_t)DENYUT_MS;
        float fase = (float)(t % periode) / periode;
        float denyut = fase < 0.5f ? fase * 2 : 2 - fase * 2;
        uint8_t a = (uint8_t)(TEBAL * (t < 250 ? 2.0f : 0.4f + 0.6f * denyut) > 255 ? 255 : TEBAL * (t < 250 ? 2.0f : 0.4f + 0.6f * denyut));

        CRect layar = { 0, 0, w, h };
        CRGBA merah = { (uint8_t)MERAH, (uint8_t)HIJAU, (uint8_t)BIRU, a };
        DrawRect(layar, merah);

        // bar sisa waktu
        float sisa = t < DURASI_MS ? 1.0f - (float)t / DURASI_MS : 0.0f;
        CRect bar = { w * 0.3f, h * 0.04f, w * 0.3f + w * 0.4f * sisa, h * 0.06f };
        CRGBA kuning = { 255, 190, 0, 230 };
        if (BAR > 0) DrawRect(bar, kuning);
    }

    // tombol ikon: gelap = belum penuh, terang dari bawah sesuai jumlah kill
    if (TombolSembunyi()) return;
    CRect k = KotakTombol();
    float isi = aktif ? 1.0f : Isi();
    bool custom = jumlahGaris > 0;
    int sisi = custom ? SISI : 64;
    int total = custom ? jumlahGaris : (int)(sizeof(IKON) / sizeof(IKON[0]));
    float px = (k.right - k.left) / sisi;
    for (int i = 0; i < total; i++) {
        int x = custom ? ikonCustom[i].x : IKON[i][0];
        int y = custom ? ikonCustom[i].y : IKON[i][1];
        int n = custom ? ikonCustom[i].n : IKON[i][2];
        CRGBA c = custom ? ikonCustom[i].warna : CRGBA{ 255, 190, 0, 235 };
        if (aktif) { c.g /= 3; c.b /= 3; }                 // merah saat aktif
        else if (y < sisi * (1.0f - isi)) { c.r /= 4; c.g /= 4; c.b /= 4; } // gelap
        CRect r = { k.left + x * px, k.top + y * px,
                    k.left + (x + n) * px, k.top + (y + 1) * px };
        DrawRect(r, c);
    }
}

#define AMBIL(var, nama) \
    *(void**)&var = (void*)aml->GetSym(game, nama); \
    if (!var) { logger->Error("Simbol tidak ketemu: %s", nama); return; }

ON_MOD_LOAD()
{
    logger->SetTag("CJBurst");
    void* game = aml->GetLibHandle("libGTASA.so");
    if (!game) return;

    AMBIL(FindPlayerPed,   "_Z13FindPlayerPedi")
    AMBIL(FindPlayerCoors, "_Z15FindPlayerCoorsi")
    AMBIL(ResetSprint,     "_ZN10CPlayerPed17ResetSprintEnergyEv")
    AMBIL(DrawRect,        "_ZN9CSprite2d8DrawRectERK5CRectRK5CRGBA")
    AMBIL(CamShake,        "_ZN7CCamera8CamShakeEffff")
    AMBIL(SedangMisi,        "_ZN11CTheScripts18IsPlayerOnAMissionEv")
    AMBIL(FindPlayerVehicle, "_Z17FindPlayerVehicleib")
    AMBIL(cutsceneJalan,     "_ZN12CCutsceneMgr10ms_runningE")
    AMBIL(gameTime,        "_ZN6CTimer22m_snTimeInMillisecondsE")
    AMBIL(rsGlobal,        "RsGlobal")
    AMBIL(theCamera,       "TheCamera")

    void *pProses, *pDamage, *pHud, *pSentuh, *pAnim;
    AMBIL(pProses, "_ZN5CGame7ProcessEv")
    AMBIL(pDamage, "_ZN28CPedDamageResponseCalculator21ComputeDamageResponseEP4CPedR18CPedDamageResponseb")
    AMBIL(pHud,    "_ZN4CHud4DrawEv")
    AMBIL(pSentuh, "_Z14AND_TouchEventiiii")
    AMBIL(pAnim, "_Z32RpAnimBlendClumpUpdateAnimationsP7RpClumpfb")
    HOOK(UpdateAnim, pAnim);
    HOOK(GameProcess, pProses);
    HOOK(ComputeDamage, pDamage);
    HOOK(HudDraw, pHud);
    HOOK(Sentuh, pSentuh);
    logger->Info("CJ Burst aktif");
}
