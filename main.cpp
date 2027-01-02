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
#include <time.h>
#include <strings.h>
#include <math.h>
#include <atomic>
#include <thread>
#include "ikon.h"
#include <sys/stat.h>
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#include "stb_image.h"

MYMOD(id.cjburst, CJBurst, 1.0, Saya)

// ===== nilai bawaan, bisa diubah di configs/cjburst.ini =====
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
static bool *pauseUser, *pauseKode;

static void* mesinSuara; // AudioEngine milik game
static bool (*RadioKendaraanAktif)(void*);
static int8_t (*StasiunRadio)(void*);

static bool RadioBunyi() // di kendaraan dan radionya disetel (bukan OFF)
{
    if (!FindPlayerVehicle(-1, false) || !RadioKendaraanAktif(mesinSuara)) return false;
    int stasiun = StasiunRadio(mesinSuara);
    return stasiun >= 1 && stasiun <= 12; // 13 = radio OFF
}

static bool MisiTerlarang();
static bool TombolSembunyi()
{
    return *cutsceneJalan || Field<uint8_t>(theCamera, 67) /* layar sinema */ || MisiTerlarang();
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
enum { S_AKTIF, S_MUSIK, S_HABIS, S_PETIR, S_DIALOG1, S_JUMLAH = S_DIALOG1 + 7 };
static SLEngineItf mesin;
static SLObjectItf mixer;
static SLPlayItf pemutar[S_JUMLAH];

static FILE* catatan;        // frmod/log.txt

// volume & aturan musik
static float VOL_MUSIK = 50, VOL_SFX = 80, MUSIK_MISI = 1, MUSIK_KENDARAAN = 0, FADE_DETIK = 1.5f;
static SLVolumeItf volMusik = nullptr;
static std::atomic<bool> mauMusik{false}, bolehMusik{true};
static std::atomic<long long> detak{0}; // terakhir kali game jalan (tidak pause)

static long long Sekarang()
{
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static void AturVolume(SLObjectItf obj, float persen)
{
    SLVolumeItf vol;
    if ((*obj)->GetInterface(obj, SL_IID_VOLUME, &vol) != SL_RESULT_SUCCESS) return;
    SLmillibel mb = persen <= 0 ? SL_MILLIBEL_MIN : (SLmillibel)(2000.0f * log10f(persen / 100.0f));
    (*vol)->SetVolumeLevel(vol, mb);
}

// satu-satunya yang mengatur musik, jadi berhenti juga saat menu pause / game di-minimize
static void JagaMusik()
{
    float level = 0; // 0..1 untuk fade
    for (;;) {
        usleep(50000);
        SLPlayItf m = pemutar[S_MUSIK];
        if (!m) continue;
        bool jalan = Sekarang() - detak < 300;
        bool bunyi = mauMusik && bolehMusik && jalan;
        float langkah = FADE_DETIK > 0.05f ? 0.05f / FADE_DETIK : 1.0f;
        level += bunyi ? langkah : -langkah;
        if (level > 1) level = 1;
        if (level < 0 || !jalan) level = 0;

        SLuint32 target = level > 0 || bunyi ? SL_PLAYSTATE_PLAYING
            : mauMusik ? SL_PLAYSTATE_PAUSED : SL_PLAYSTATE_STOPPED;
        if (volMusik) {
            float g = VOL_MUSIK / 100.0f * level;
            (*volMusik)->SetVolumeLevel(volMusik, g <= 0.001f ? SL_MILLIBEL_MIN : (SLmillibel)(2000.0f * log10f(g)));
        }
        SLuint32 kini;
        if ((*m)->GetPlayState(m, &kini) == SL_RESULT_SUCCESS && kini != target)
            (*m)->SetPlayState(m, target);
    }
}

static void MuatSatu(int i, const char* folder, const char* nama, bool ulang)
{
    char file[512];
    const char* jenis[] = { "mp3", "ogg", "wav" };
    FILE* f = nullptr;
    for (int n = 0; n < 3 && !f; n++) {
        snprintf(file, sizeof(file), "%s%s.%s", folder, nama, jenis[n]);
        f = fopen(file, "rb");
    }
    if (!f) { if (catatan) fprintf(catatan, "%s: FILE TIDAK ADA\n", nama); return; }
    fclose(f);
    // dibuka oleh game sendiri: pemutar Android tidak boleh membaca Android/data
    int fd = open(file, O_RDONLY);
    if (fd < 0) { if (catatan) fprintf(catatan, "%s: tidak bisa dibuka\n", nama); return; }

    SLDataLocator_AndroidFD lokasi = { SL_DATALOCATOR_ANDROIDFD, fd, 0, SL_DATALOCATOR_ANDROIDFD_USE_FILE_SIZE };
    SLDataFormat_MIME format = { SL_DATAFORMAT_MIME, nullptr, SL_CONTAINERTYPE_UNSPECIFIED };
    SLDataSource sumber = { &lokasi, &format };
    SLDataLocator_OutputMix keluar = { SL_DATALOCATOR_OUTPUTMIX, mixer };
    SLDataSink tujuan = { &keluar, nullptr };
    const SLInterfaceID id[] = { SL_IID_SEEK, SL_IID_VOLUME };
    const SLboolean wajib[] = { SL_BOOLEAN_TRUE, SL_BOOLEAN_TRUE };

    SLObjectItf obj;
    if ((*mesin)->CreateAudioPlayer(mesin, &obj, &sumber, &tujuan, 2, id, wajib) != SL_RESULT_SUCCESS) { if (catatan) fprintf(catatan, "%s: gagal buat pemutar\n", nama); return; }
    if ((*obj)->Realize(obj, SL_BOOLEAN_FALSE) != SL_RESULT_SUCCESS) { if (catatan) fprintf(catatan, "%s: format tidak bisa diputar\n", nama); (*obj)->Destroy(obj); return; }
    SLSeekItf cari;
    if (ulang && (*obj)->GetInterface(obj, SL_IID_SEEK, &cari) == SL_RESULT_SUCCESS)
        (*cari)->SetLoop(cari, SL_BOOLEAN_TRUE, 0, SL_TIME_UNKNOWN);
    AturVolume(obj, i == S_MUSIK ? VOL_MUSIK : VOL_SFX);
    (*obj)->GetInterface(obj, SL_IID_PLAY, &pemutar[i]);
    if (i == S_MUSIK) (*obj)->GetInterface(obj, SL_IID_VOLUME, &volMusik);
    if (catatan) fprintf(catatan, "%s: OK (%s)\n", nama, file);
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

static const char* CONFIG_BAWAAN =
    "; CJ Burst - ubah angkanya, lalu buka ulang game\n"
    "; Burst\n"
    "durasi = 30\n"
    "damage = 4\n"
    "cepat = 1.5\n"
    "butuh_kill = 20\n"
    "; Efek layar (warna 0-255)\n"
    "merah = 200\n"
    "hijau = 20\n"
    "biru = 0\n"
    "tebal = 80\n"
    "denyut = 800\n"
    "getar = 0.08\n"
    "bar = 1\n"
    "bar_x = 0.32\n"
    "bar_y = 0.045\n"
    "bar_lebar = 0.36\n"
    "bar_tinggi = 0.032\n"
    "; Tombol (posisi 0.0 - 1.0)\n"
    "tombol_x = 0.04\n"
    "tombol_y = 0.45\n"
    "tombol_ukuran = 0.12\n"
    "durasi_dari_stats = 1\n"
    "durasi_min = 15\n"
    "durasi_max = 60\n"
    "sinematik = 1\n"
    "anim_lambat = 0.25\n"
    "langit = 1\n"
    "petir = 1\n"
    "teks_dialog = 1\n"
    "ukuran_teks = 1\n"
    "musik_misi = 1\n"
    "fade_musik = 1.5\n"
    "; Suara (volume 0-100)\n"
    "volume_musik = 50\n"
    "volume_sfx = 80\n"
    ""
    "musik_di_kendaraan = 0\n"
    "matikan_musik_lain = 1\n"
;

static float BAR_X = 0.32f, BAR_Y = 0.045f, BAR_LEBAR = 0.36f, BAR_TINGGI = 0.032f;

static float MATIKAN_LAIN = 1;

// ================= SINEMATIK, DIALOG, LANGIT, PETIR =================
static float SINEMATIK = 1, LANGIT = 1, PETIR = 1, DARI_STATS = 1, DURASI_MIN = 15, DURASI_MAKS = 60;
static float ANIM_LAMBAT = 0.25f, TEKS = 1, UKURAN_TEKS = 1;

static char folderAset[400];
static bool sinema = false;
static uint32_t sinemaMulai = 0, teksSampai = 0;
static uint16_t padLama = 0;
static int faseAnim = 0, nomorDialog = 0;
static const uint32_t FASE_A = 2400, FASE_B = 2000;
static char dialog[7][128] = {
    "Aw shit, here we go again!", "Lu salah cari lawan, homie!", "Grove Street. Selamanya!",
    "Sekarang giliran gue!", "Semua gara-gara lu, Smoke!", "Gue udah capek sabar!", "Maju semua, sini!" };

static void MuatSetting(const char* folder)
{
    struct { const char* nama; float* nilai; float min, maks; } daftar[] = {
        { "durasi", &DURASI_DETIK, 1, 600 }, { "damage", &KALI_DAMAGE, 1, 100 },
        { "getar", &GETAR, 0, 1 }, { "merah", &MERAH, 0, 255 }, { "hijau", &HIJAU, 0, 255 },
        { "biru", &BIRU, 0, 255 }, { "tebal", &TEBAL, 0, 255 }, { "denyut", &DENYUT_MS, 100, 10000 },
        { "bar", &BAR, 0, 1 }, { "matikan_musik_lain", &MATIKAN_LAIN, 0, 1 }, { "bar_x", &BAR_X, 0, 1 }, { "bar_y", &BAR_Y, 0, 1 },
        { "bar_lebar", &BAR_LEBAR, 0.1f, 0.9f }, { "bar_tinggi", &BAR_TINGGI, 0.01f, 0.1f }, { "butuh_kill", &BUTUH_KILL, 0, 1000 }, { "cepat", &CEPAT, 1, 2.5f },
        { "durasi_dari_stats", &DARI_STATS, 0, 1 }, { "durasi_min", &DURASI_MIN, 1, 600 },
        { "durasi_max", &DURASI_MAKS, 1, 600 }, { "sinematik", &SINEMATIK, 0, 1 }, { "anim_lambat", &ANIM_LAMBAT, 0.05f, 1 },
        { "langit", &LANGIT, 0, 1 }, { "petir", &PETIR, 0, 1 }, { "teks_dialog", &TEKS, 0, 1 },
        { "ukuran_teks", &UKURAN_TEKS, 0.3f, 3 }, { "fade_musik", &FADE_DETIK, 0, 10 },
        { "volume_musik", &VOL_MUSIK, 0, 100 }, { "volume_sfx", &VOL_SFX, 0, 100 },
        { "musik_misi", &MUSIK_MISI, 0, 1 }, { "musik_di_kendaraan", &MUSIK_KENDARAAN, 0, 1 }, { "tombol_x", &TOMBOL_X, 0, 1 }, { "tombol_y", &TOMBOL_Y, 0, 1 },
        { "tombol_ukuran", &TOMBOL_UKURAN, 0.03f, 0.5f } };

    char file[512], baris[128], nama[32];
    snprintf(file, sizeof(file), "%scjburst.ini", folder);
    if (access(file, F_OK) != 0) { // belum ada: buat dengan nilai bawaan
        FILE* baru = fopen(file, "w");
        if (baru) { fputs(CONFIG_BAWAAN, baru); fclose(baru); }
    }
    if (catatan) fprintf(catatan, "config: %s\n", file);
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

static const char* akarGame; // folder files yang dipakai game

static bool Ada(const char* folder)
{
    const char* cek[] = { "musik.mp3", "musik.ogg", "musik.wav", "aktif.mp3", "aktif.ogg", "aktif.wav", "ikon.png" };
    char file[512];
    for (const char* n : cek) {
        snprintf(file, sizeof(file), "%s%s", folder, n);
        if (access(file, R_OK) == 0) return true;
    }
    return false;
}

// musik mod lain (wanted, gang war, dll.) yang diputar lewat BASS
static int (*BassPause)();
static int (*BassStart)();
static unsigned (*BassStatus)(); // 1 = sedang jalan
static bool bassKitaJeda = false;

static void CariBASS()
{
    FILE* f = fopen("/proc/self/maps", "r");
    if (!f) return;
    char baris[600];
    while (!BassPause && fgets(baris, sizeof(baris), f)) {
        char* jalur = strchr(baris, '/');
        if (!jalur) continue;
        jalur[strcspn(jalur, "\n")] = 0;
        char* nama = strrchr(jalur, '/') + 1;
        if (!strstr(nama, "bass") && !strstr(nama, "BASS") && !strstr(nama, "Bass")) continue;
        void* h = aml->GetLibHandle(jalur);
        if (!h) continue;
        *(void**)&BassPause  = (void*)aml->GetSym(h, "BASS_Pause");
        *(void**)&BassStart  = (void*)aml->GetSym(h, "BASS_Start");
        *(void**)&BassStatus = (void*)aml->GetSym(h, "BASS_IsStarted");
        if (catatan) fprintf(catatan, "BASS di %s: %s\n", jalur, BassPause ? "OK" : "tidak ada fungsinya");
    }
    fclose(f);
}

static void AturMusikLain()
{
    if (!BassPause || !BassStart || !BassStatus) return;
    bool jeda = MATIKAN_LAIN > 0 && aktif && bolehMusik && pemutar[S_MUSIK];
    if (jeda) {
        if (BassStatus() == 1) { BassPause(); bassKitaJeda = true; } // diulang kalau mod lain menyalakan lagi
    } else if (bassKitaJeda) {
        BassStart(); // lanjut dari posisi terakhir
        bassKitaJeda = false;
    }
}

static void Putar(int i);
static void* (*AmbilBlok)(const char*);
static void* (*AmbilAnim)(const char*, const void*);
static void (*MuatIFP)(void*, bool, const char (*)[32]);
static void* (*StreamBuka)(int, int, const void*);
static void (*StreamTutup)(void*, void*);
static void* (*CampurAnim)(void*, void*, int, float);
static void* (*CampurAnimId)(void*, int, int, float);
static void* (*CariAnim)(void*, const char*);
static char* (*AmbilPad)(int);
static void (*KameraTetap)(void*, const CVector*, const CVector*);
static void (*KameraLihat)(void*, const CVector*, short, int);
static void (*KameraPulih)(void*);
static float (*NilaiStat)(uint16_t);
static char** skripAktif;
static void (*GxtAscii)(const char*, uint16_t*);
static void (*FontWarna)(CRGBA);
static void (*FontGaya)(uint8_t);
static void (*FontRata)(uint8_t);
static void (*FontSkala)(float);
static void (*FontLebar)(float);
static void (*FontTepi)(int8_t);
static void (*FontCetak)(float, float, uint16_t*);
static void (*FontKirim)();
static void* (*ImageBuat)(int, int, int);
static void (*ImageHapus)(void*);
static void* (*RasterBuat)(int, int, int, int);
static void* (*RasterIsi)(void*, void*);
static void* (*TeksturBuat)(void*);
static void (*SpriteGambar)(void**, const CRect&, const CRGBA&);
static void* langit = nullptr;

// misi terakhir bagian 3: Burst dimatikan
static bool MisiTerlarang()
{
    int batas = 0;
    for (char* s = *skripAktif; s && batas < 200; s = *(char**)s, batas++)
        if (!strncasecmp(s + 16, "finalec", 7) || !strncasecmp(s + 16, "finalc", 6)) return true;
    return false;
}

static uint32_t HitungDurasi()
{
    float detik = DURASI_DETIK;
    if (DARI_STATS > 0) {
        float total = 0;
        const uint16_t id[] = { 22 /* stamina */, 23 /* muscle */, 68 /* respect */ };
        for (uint16_t i : id) { float v = NilaiStat(i) / 1000.0f; total += v < 0 ? 0 : v > 1 ? 1 : v; }
        detik = DURASI_MIN + (DURASI_MAKS - DURASI_MIN) * total / 3.0f;
    }
    return (uint32_t)(detik * 1000);
}

static void MuatAnimasi(const char* paket, const char* nama)
{
    if (AmbilBlok(paket)) return;
    char file[512];
    snprintf(file, sizeof(file), "%s%s.ifp", folderAset, nama);
    FILE* f = fopen(file, "rb");
    if (!f) { if (catatan) fprintf(catatan, "%s.ifp: TIDAK ADA\n", nama); return; }
    static uint8_t data[2][65536];
    static int ke = 0;
    uint8_t* buf = data[ke++ & 1];
    size_t n = fread(buf, 1, 65536, f);
    fclose(f);
    if (n < 40 || n == 65536 || memcmp(buf, "ANP3", 4)) return;
    struct { uint8_t* awal; uint32_t panjang; } mem = { buf, (uint32_t)n };
    void* s = StreamBuka(3 /* memori */, 1 /* baca */, &mem);
    if (!s) return;
    MuatIFP(s, true, nullptr);
    StreamTutup(s, nullptr);
    if (catatan) fprintf(catatan, "%s.ifp: %s\n", nama, AmbilBlok(paket) ? "OK" : "gagal");
}

static void* Putaranim(void* ped, const char* paket, const char* nama, int flag)
{
    void* blok = AmbilBlok(paket);
    void* anim = blok ? AmbilAnim(nama, blok) : nullptr;
    void* clump = Field<void*>(ped, 32);
    return (anim && clump) ? CampurAnim(clump, anim, flag, 4.0f) : nullptr;
}

static void MuatLangit()
{
    char file[512];
    int w, h, k;
    uint8_t* data = nullptr;
    const char* jenis[] = { "jpg", "png" };
    for (int i = 0; i < 2 && !data; i++) {
        snprintf(file, sizeof(file), "%slangit.%s", folderAset, jenis[i]);
        data = stbi_load(file, &w, &h, &k, 4);
    }
    if (!data) return; // pakai merah polos

    static uint32_t piksel[512 * 256];
    for (int y = 0; y < 256; y++)
        for (int x = 0; x < 512; x++)
            piksel[y * 512 + x] = ((uint32_t*)data)[(y * h / 256) * w + x * w / 512];
    stbi_image_free(data);

    char* img = (char*)ImageBuat(512, 256, 32);
    if (!img) return;
    *(int*)(img + 16) = 512 * 4;
    *(uint8_t**)(img + 24) = (uint8_t*)piksel;
    void* raster = RasterBuat(512, 256, 32, 0x504);
    if (raster && RasterIsi(raster, img)) langit = TeksturBuat(raster);
    ImageHapus(img);
}

static void MuatDialog()
{
    char file[512], baris[128];
    snprintf(file, sizeof(file), "%sdialog.txt", folderAset);
    FILE* f = fopen(file, "r");
    if (!f) return;
    for (int i = 0; i < 7 && fgets(baris, sizeof(baris), f); i++) {
        baris[strcspn(baris, "\r\n")] = 0;
        if (baris[0]) strcpy(dialog[i], baris);
    }
    fclose(f);
}

static void KameraSinema(void* ped, uint32_t t)
{
    char* m = Field<char*>(ped, 24);
    if (!m) return;
    CVector r = *(CVector*)m, d = *(CVector*)(m + 16), p = *(CVector*)(m + 48);
    float sudut = 0, jarak, tinggi, lihat;
    if (t < FASE_A) { // mulai dari wajah, lalu zoom out
        float u = (float)t / FASE_A;
        u = u * u * (3 - 2 * u);
        jarak = 0.75f + 2.45f * u; tinggi = 0.65f; lihat = 0.65f - 0.4f * u;
    } else {          // berputar mulus ke belakang CJ
        float u = (float)(t - FASE_A) / FASE_B;
        if (u > 1) u = 1;
        u = u * u * (3 - 2 * u);
        sudut = 3.14159f * u; jarak = 3.2f + 0.8f * u; tinggi = 0.65f + 0.35f * u; lihat = 0.25f + 0.25f * u;
    }
    float c = cosf(sudut) * jarak, s = sinf(sudut) * jarak;
    CVector dari = { p.x + d.x * c + r.x * s, p.y + d.y * c + r.y * s, p.z + tinggi };
    CVector ke = { p.x, p.y, p.z + lihat }, nol = { 0, 0, 0 };
    KameraTetap(theCamera, &dari, &nol);
    KameraLihat(theCamera, &ke, 2 /* langsung */, 1 /* skrip */);
}

static void MulaiSinema(void* ped)
{
    teksSampai = *gameTime + 3000;
    nomorDialog = (nomorDialog + 1 + *gameTime % 6) % 7;
    Putar(S_DIALOG1 + nomorDialog);
    if (SINEMATIK <= 0 || FindPlayerVehicle(-1, false)) return;

    MuatAnimasi("yuanqidan", "dbz_3");
    MuatAnimasi("sspark", "sbeam");
    char* pad = AmbilPad(0);
    padLama = *(uint16_t*)(pad + 272);
    *(uint16_t*)(pad + 272) |= 0x20; // kontrol pemain dikunci
    sinema = true;
    faseAnim = 0;
    sinemaMulai = *gameTime;
    Putar(S_PETIR);
    void* a = Putaranim(ped, "yuanqidan", "dbz_3", 0x14);
    if (a) Field<float>(a, 60) = ANIM_LAMBAT;
    KameraSinema(ped, 0);
}

static void AkhiriSinema(void* ped)
{
    if (!sinema) return;
    sinema = false;
    char* pad = AmbilPad(0);
    *(uint16_t*)(pad + 272) = (*(uint16_t*)(pad + 272) & ~0x20) | (padLama & 0x20);
    void* clump = ped ? Field<void*>(ped, 32) : nullptr;
    if (clump) {
        void* a = CariAnim(clump, "sbeam");
        if (a) Field<float>(a, 52) = -6.0f; // memudar lalu hilang
        CampurAnimId(clump, 0, 3 /* diam */, 6.0f);
    }
    KameraPulih(theCamera);
}

static void UpdateSinema(void* ped)
{
    uint32_t t = *gameTime - sinemaMulai;
    if (faseAnim == 0 && t >= FASE_A) {
        faseAnim = 1;
        Putaranim(ped, "sspark", "sbeam", 0x16); // loop, kecepatan normal
    }
    if (t >= FASE_A + FASE_B) { AkhiriSinema(ped); return; }
    KameraSinema(ped, t);
}

static void PetakPetir(float x, float y, float s, CRGBA c)
{
    CRect r = { x - s, y - s, x + s, y + s };
    DrawRect(r, c);
}

static void GambarSinema(float w, float h)
{
    if (sinema && PETIR > 0) {
        uint32_t t = *gameTime - sinemaMulai, acak = t / 110 * 2654435761u;
        if (t % 700 < 70) { CRect l = { 0, 0, w, h }; CRGBA putih = { 255, 220, 220, 70 }; DrawRect(l, putih); }
        for (int b = 0; b < 2; b++) {
            acak = acak * 1103515245u + 12345;
            float x = (b ? 0.72f : 0.06f) * w + (acak >> 16) % 1000 / 1000.0f * w * 0.22f, y = 0;
            for (int i = 0; i < 9; i++) {
                acak = acak * 1103515245u + 12345;
                float nx = x + ((int)((acak >> 16) % 200) - 100) / 100.0f * w * 0.035f, ny = y + h * 0.075f;
                for (int j = 0; j < 14; j++) {
                    float u = j / 14.0f;
                    PetakPetir(x + (nx - x) * u, y + (ny - y) * u, h * 0.006f, { 255, 60, 60, 110 });
                    PetakPetir(x + (nx - x) * u, y + (ny - y) * u, h * 0.0022f, { 255, 245, 245, 255 });
                }
                x = nx; y = ny;
            }
        }
    }
    if (TEKS > 0 && *gameTime < teksSampai && !*cutsceneJalan) {
        static uint16_t gxt[160];
        GxtAscii(dialog[nomorDialog], gxt);
        FontGaya(1);
        FontRata(0 /* tengah */);
        FontSkala(h / 600.0f * UKURAN_TEKS);
        FontLebar(w * 0.8f);
        FontTepi(2);
        FontWarna({ 255, 235, 200, 255 });
        FontCetak(w * 0.5f, h * 0.78f, gxt);
        FontKirim();
    }
}

DECL_HOOKv(GambarAwan)
{
    GambarAwan();
    if (!sinema || LANGIT <= 0) return;
    float w = (float)*(int*)(rsGlobal + 8), h = (float)*(int*)(rsGlobal + 12);
    CRect layar = { 0, 0, w, h };
    if (langit) { CRGBA putih = { 255, 255, 255, 255 }; SpriteGambar(&langit, layar, putih); }
    else { CRGBA merah = { 150, 0, 0, 255 }; DrawRect(layar, merah); }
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

    // cari frmod di beberapa lokasi yang mungkin
    const char* pola[] = {
        "/storage/emulated/0/Android_unprotected/data/%s/files/frmod/",
        "/storage/emulated/0/Android_unprotected/%s/files/frmod/",
        "/storage/emulated/0/android_unprotected/data/%s/files/frmod/",
        "/storage/emulated/0/android_unprotected/%s/files/frmod/",
        "/storage/emulated/0/Android/data/%s/files/frmod/" };
    char folder[400], coba[400];
    if (akarGame && akarGame[0]) snprintf(folder, sizeof(folder), "%s%sfrmod/", akarGame,
                                          akarGame[strlen(akarGame) - 1] == '/' ? "" : "/");
    else snprintf(folder, sizeof(folder), pola[4], paket);
    if (!Ada(folder)) {
        for (const char* p : pola) {
            snprintf(coba, sizeof(coba), p, paket);
            if (Ada(coba)) { strcpy(folder, coba); break; }
        }
    }
    mkdir(folder, 0775); // dibuat otomatis kalau belum ada
    snprintf(folderAset, sizeof(folderAset), "%s", folder);

    char log[512];
    snprintf(log, sizeof(log), "%slog.txt", folder);
    catatan = fopen(log, "w");
    if (catatan) fprintf(catatan, "folder: %s\n", folder);

    MuatIkon(folder);
    // folder config AML: sejajar dengan folder files
    char config[450], lain[450];
    snprintf(config, sizeof(config), "%s", folder);
    char* potong = strstr(config, "files/frmod/");
    if (potong) strcpy(potong, "configs/");
    snprintf(lain, sizeof(lain), "/storage/emulated/0/Android/data/%s/configs/", paket);
    if (access(config, F_OK) != 0 && access(lain, F_OK) == 0) strcpy(config, lain);
    mkdir(config, 0775);
    MuatSetting(config);

    SLObjectItf obj;
    if (slCreateEngine(&obj, 0, nullptr, 0, nullptr, nullptr) != SL_RESULT_SUCCESS) return;
    (*obj)->Realize(obj, SL_BOOLEAN_FALSE);
    (*obj)->GetInterface(obj, SL_IID_ENGINE, &mesin);
    if ((*mesin)->CreateOutputMix(mesin, &mixer, 0, nullptr, nullptr) != SL_RESULT_SUCCESS) return;
    (*mixer)->Realize(mixer, SL_BOOLEAN_FALSE);

    MuatSatu(S_AKTIF, folder, "aktif", false);
    MuatSatu(S_MUSIK, folder, "musik", true);
    MuatSatu(S_HABIS, folder, "habis", false);
    MuatSatu(S_PETIR, folder, "petir", false);
    for (int i = 0; i < 7; i++) {
        char nama[16];
        snprintf(nama, sizeof(nama), "dialog%d", i + 1);
        MuatSatu(S_DIALOG1 + i, folder, nama, false);
    }
    MuatDialog();
    MuatLangit();
    MuatAnimasi("yuanqidan", "dbz_3");
    MuatAnimasi("sspark", "sbeam");
    std::thread(JagaMusik).detach();
    CariBASS();
    if (catatan) { fclose(catatan); catatan = nullptr; }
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

static void AkhiriSinema(void* ped);
static void Selesai(void* ped)
{
    AkhiriSinema(ped == pemain ? ped : nullptr);
    if (ped && ped == pemain) {
        uint32_t& f = Field<uint32_t>(ped, OFF_PHYSFLAGS);
        f = (f & ~KEBAL) | (flagLama & KEBAL);
    }
    aktif = false;
    pemain = nullptr;
    mauMusik = false;
    Putar(S_HABIS);
}

DECL_HOOKv(GameProcess)
{
    GameProcess();
    MuatFile();
    if (!*pauseUser && !*pauseKode) detak = Sekarang();
    bolehMusik = (MUSIK_MISI > 0 || (!SedangMisi() && !*cutsceneJalan)) &&
                 (MUSIK_KENDARAAN > 0 || !RadioBunyi());
    AturMusikLain();
    void* ped = FindPlayerPed(-1);
    if (!ped) { AkhiriSinema(nullptr); aktif = false; ditekan = false; mauMusik = false; return; }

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
        mauMusik = true;
        DURASI_MS = HitungDurasi();
        MulaiSinema(ped);
    }

    // mati/ganti save/waktu habis
    if (ped != pemain || MisiTerlarang() || (!sinema && *gameTime - mulai >= DURASI_MS)) { Selesai(ped); return; }
    if (sinema && (*cutsceneJalan || Field<float>(ped, OFF_HEALTH) <= 0.0f)) AkhiriSinema(ped);

    Field<uint32_t>(ped, OFF_PHYSFLAGS) |= KEBAL;
    Field<float>(ped, OFF_HEALTH) = Field<float>(ped, OFF_MAXHEALTH);
    Field<float>(ped, OFF_ARMOUR) = 100.0f;
    ResetSprint(ped);

    if (sinema) { // waktu Burst baru dihitung setelah adegan selesai
        mulai = *gameTime;
        UpdateSinema(ped);
        return;
    }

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
    if (aktif && !sinema && pemain && clump == Field<void*>(pemain, 32)) waktu *= CEPAT;
    UpdateAnim(clump, waktu, layar);
}

// kotak miring, digambar per baris; atas/bawah = warna gradasi
static void Miring(float x, float y, float lebar, float tinggi, CRGBA atas, CRGBA bawah)
{
    const int N = 10;
    float baris = tinggi / N, geser = tinggi * 0.6f;
    for (int i = 0; i < N; i++) {
        float t = i / (float)(N - 1);
        float dx = geser * (1.0f - t);
        CRGBA c = { (uint8_t)(atas.r + (bawah.r - atas.r) * t), (uint8_t)(atas.g + (bawah.g - atas.g) * t),
                    (uint8_t)(atas.b + (bawah.b - atas.b) * t), (uint8_t)(atas.a + (bawah.a - atas.a) * t) };
        CRect r = { x + dx, y + baris * i, x + dx + lebar, y + baris * (i + 1) };
        DrawRect(r, c);
    }
}

static void GambarBar(float w, float h, float sisa, uint32_t t)
{
    float x = w * BAR_X, y = h * BAR_Y, L = w * BAR_LEBAR, T = h * BAR_TINGGI;
    float tepi = T * 0.18f;
    bool kritis = sisa * DURASI_MS < 5000 && (t / 200) % 2 == 0; // kedip 5 detik terakhir

    Miring(x - tepi * 2, y - tepi * 2, L + tepi * 4, T + tepi * 4, { 0, 0, 0, 90 }, { 0, 0, 0, 90 });   // bayangan
    Miring(x - tepi, y - tepi, L + tepi * 2, T + tepi * 2, { 255, 220, 120, 255 }, { 200, 120, 20, 255 }); // bingkai emas
    Miring(x, y, L, T, { 25, 12, 10, 240 }, { 45, 20, 14, 240 });                                        // dasar

    CRGBA atas  = kritis ? CRGBA{ 255, 255, 255, 255 } : CRGBA{ 255, 230, 90, 255 };
    CRGBA bawah = kritis ? CRGBA{ 255, 40, 40, 255 }   : CRGBA{ 220, 45, 0, 255 };
    float isi = L * sisa;
    if (isi > 1.0f) {
        Miring(x, y, isi, T, atas, bawah);
        Miring(x, y + T * 0.1f, isi, T * 0.18f, { 255, 255, 255, 130 }, { 255, 255, 255, 40 });  // kilap
        float ujung = isi < T * 0.25f ? isi : T * 0.25f;
        Miring(x + isi - ujung, y, ujung, T, { 255, 255, 255, 230 }, { 255, 200, 80, 180 });     // ujung menyala
    }
    for (int i = 1; i < 10; i++) // garis sekat
        Miring(x + L * i / 10.0f, y, tepi * 0.7f, T, { 0, 0, 0, 110 }, { 0, 0, 0, 110 });

    // lambang burst di kiri bar
    float u = T * 2.2f, px = u / 64.0f, ix = x - u - tepi * 3, iy = y + T / 2 - u / 2;
    for (auto& r : IKON) {
        CRect k = { ix + r[0] * px, iy + r[1] * px, ix + (r[0] + r[2]) * px, iy + (r[1] + 1) * px };
        DrawRect(k, kritis ? CRGBA{ 255, 60, 40, 255 } : CRGBA{ 255, 200, 40, 255 });
    }
}

DECL_HOOKv(HudDraw)
{
    HudDraw();
    GambarSinema((float)*(int*)(rsGlobal + 8), (float)*(int*)(rsGlobal + 12));
    if (sinema) return;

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
        if (BAR > 0) GambarBar(w, h, sisa, t);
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
    akarGame = (const char*)aml->GetSym(game, "StorageRootBuffer"); // boleh kosong
    AMBIL(SedangMisi,        "_ZN11CTheScripts18IsPlayerOnAMissionEv")
    AMBIL(FindPlayerVehicle, "_Z17FindPlayerVehicleib")
    AMBIL(cutsceneJalan,     "_ZN12CCutsceneMgr10ms_runningE")
    AMBIL(mesinSuara,          "AudioEngine")
    AMBIL(RadioKendaraanAktif, "_ZN12CAudioEngine20IsVehicleRadioActiveEv")
    AMBIL(StasiunRadio,        "_ZN12CAudioEngine24GetCurrentRadioStationIDEv")
    AMBIL(pauseUser,         "_ZN6CTimer11m_UserPauseE")
    AMBIL(pauseKode,         "_ZN6CTimer11m_CodePauseE")
    AMBIL(AmbilBlok,   "_ZN12CAnimManager17GetAnimationBlockEPKc")
    AMBIL(AmbilAnim,   "_ZN12CAnimManager12GetAnimationEPKcPK10CAnimBlock")
    AMBIL(MuatIFP,     "_ZN12CAnimManager12LoadAnimFileEP8RwStreambPA32_Kc")
    AMBIL(StreamBuka,  "_Z12RwStreamOpen12RwStreamType18RwStreamAccessTypePKv")
    AMBIL(StreamTutup, "_Z13RwStreamCloseP8RwStreamPv")
    AMBIL(CampurAnim,  "_ZN12CAnimManager14BlendAnimationEP7RpClumpP19CAnimBlendHierarchyif")
    AMBIL(CampurAnimId,"_ZN12CAnimManager14BlendAnimationEP7RpClump12AssocGroupId11AnimationIdf")
    AMBIL(CariAnim,    "_Z30RpAnimBlendClumpGetAssociationP7RpClumpPKc")
    AMBIL(AmbilPad,    "_ZN4CPad6GetPadEi")
    AMBIL(KameraTetap, "_ZN7CCamera26SetCamPositionForFixedModeERK7CVectorS2_")
    AMBIL(KameraLihat, "_ZN7CCamera19TakeControlNoEntityERK7CVectorsi")
    AMBIL(KameraPulih, "_ZN7CCamera18RestoreWithJumpCutEv")
    AMBIL(NilaiStat,   "_ZN6CStats12GetStatValueEt")
    AMBIL(skripAktif,  "_ZN11CTheScripts14pActiveScriptsE")
    AMBIL(GxtAscii,    "_Z14AsciiToGxtCharPKcPt")
    AMBIL(FontWarna,   "_ZN5CFont8SetColorE5CRGBA")
    AMBIL(FontGaya,    "_ZN5CFont12SetFontStyleEh")
    AMBIL(FontRata,    "_ZN5CFont14SetOrientationEh")
    AMBIL(FontSkala,   "_ZN5CFont8SetScaleEf")
    AMBIL(FontLebar,   "_ZN5CFont13SetCentreSizeEf")
    AMBIL(FontTepi,    "_ZN5CFont7SetEdgeEa")
    AMBIL(FontCetak,   "_ZN5CFont11PrintStringEffPt")
    AMBIL(FontKirim,   "_ZN5CFont16RenderFontBufferEv")
    AMBIL(ImageBuat,   "_Z13RwImageCreateiii")
    AMBIL(ImageHapus,  "_Z14RwImageDestroyP7RwImage")
    AMBIL(RasterBuat,  "_Z14RwRasterCreateiiii")
    AMBIL(RasterIsi,   "_Z20RwRasterSetFromImageP8RwRasterP7RwImage")
    AMBIL(TeksturBuat, "_Z15RwTextureCreateP8RwRaster")
    AMBIL(SpriteGambar,"_ZN9CSprite2d4DrawERK5CRectRK5CRGBA")
    void* pAwan;
    AMBIL(pAwan,       "_ZN7CClouds6RenderEv")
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
    HOOK(GambarAwan, pAwan);
    HOOK(ComputeDamage, pDamage);
    HOOK(HudDraw, pHud);
    HOOK(Sentuh, pSentuh);
    logger->Info("CJ Burst aktif");
}
