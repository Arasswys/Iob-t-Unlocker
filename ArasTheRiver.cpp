// ArasTheRiver.sys üzerinden parametreli dosya işlemleri.
// Kullanım:
//   <exe_adi> --delete "C:\d.txt"
//   <exe_adi> --unlock "C:\d.txt"
//   <exe_adi> --rename "C:\a.txt" "C:\b.txt"
//   <exe_adi> --move   "C:\a.txt" "D:\b.txt"
//   <exe_adi> --copy   "C:\a.txt" "D:\b.txt"
// Derleme: x64, Yönetici (Administrator). C++17.
// urlmon.lib ile bağlayın: #pragma comment(lib, "urlmon.lib")

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <urlmon.h>
#include <iostream>
#include <string>
#include <vector>
#include <fstream>
#include <cstdint>
#include <iomanip>

#pragma comment(lib, "urlmon.lib")

#pragma pack(push, 1)
struct ULK_BUFFER {
    WCHAR  SourcePath[264];   // 0x000: kaynak Win32 yolu (C:\...)
    WCHAR  DestPath[264];     // 0x210: hedef Win32 yolu (çift yol işlemleri için)
    DWORD  OperationType;     // 0x420: 0=unlock 1=delete 2=rename(ham) 3=move 4=copy
    DWORD  Flags;             // 0x424: 0x3
};
#pragma pack(pop)
static_assert(sizeof(ULK_BUFFER) == 0x428, "ULK_BUFFER boyutu 0x428 olmalidir");

// ---------------------------------------------------------------------------
// İşlem tipleri (sürücünün kabul ettiği değerler).
// NOT: --rename, güvenilirlik için OperationType=3 (move) olarak eşlenir.
//      Sürücünün ham rename opcode'u (2) ERROR_INVALID_NAME (123) döndürür.
// ---------------------------------------------------------------------------
enum class IslemTipi : DWORD {
    KilitAc = 0,   // --unlock
    Sil = 1,   // --delete
    YenidenAd = 3,   // --rename  → move (copy+delete) olarak yürütülür
    Tasi = 3,   // --move
    Kopyala = 4    // --copy
};

struct Komut {
    IslemTipi    islem = IslemTipi::Sil;
    std::wstring kaynak;
    std::wstring hedef;
    bool         ciftYol = false;
    bool         gecerli = false;
};

// ---------------------------------------------------------------------------
// Checksum hesaplama: bayt-bayt XOR + değişimli topla/çıkar.
// ---------------------------------------------------------------------------
static void HesaplaChecksum(const std::vector<uint8_t>& v, uint8_t& x, uint32_t& a) {
    x = 0; a = 0;
    for (size_t i = 0; i < v.size(); ++i) {
        x ^= v[i];
        if ((i & 1) == 0) a += v[i];
        else              a -= v[i];
    }
}

static bool Oku(const std::wstring& yol, std::vector<uint8_t>& cikti) {
    std::ifstream f(yol, std::ios::binary | std::ios::ate);
    if (!f) return false;
    std::streamsize sz = f.tellg();
    f.seekg(0);
    cikti.resize((size_t)sz);
    return (bool)f.read((char*)cikti.data(), sz);
}

static bool Yaz(const std::wstring& yol, const std::vector<uint8_t>& veri) {
    std::ofstream f(yol, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write((const char*)veri.data(), (std::streamsize)veri.size());
    return f.good();
}

// ---------------------------------------------------------------------------
// Checksum dolgusu üretimi (parity-farkında).
// ---------------------------------------------------------------------------
static bool DolguUret(const std::vector<uint8_t>& veri, std::vector<uint8_t>& dolgu) {
    const uint8_t  hedefXor = 0x2B;
    const uint32_t hedefAlt = 0x00A88677;

    uint8_t  curXor; uint32_t curAlt;
    HesaplaChecksum(veri, curXor, curAlt);
    dolgu.clear();

    if (curXor == hedefXor && curAlt == hedefAlt) return true;

    int64_t diff = (int64_t)hedefAlt - (int64_t)curAlt;
    bool nEven = (veri.size() % 2 == 0);

    while (diff > 254 || diff < -254) {
        if (diff > 254) {
            if (nEven) { dolgu.push_back(0xFF); dolgu.push_back(0x00); }
            else { dolgu.push_back(0x00); dolgu.push_back(0xFF); }
            curAlt += 255; curXor ^= 0xFF; diff -= 255;
        }
        else {
            if (nEven) { dolgu.push_back(0x00); dolgu.push_back(0xFF); }
            else { dolgu.push_back(0xFF); dolgu.push_back(0x00); }
            curAlt -= 255; curXor ^= 0xFF; diff += 255;
        }
    }

    uint8_t xorFark = curXor ^ hedefXor;
    bool bulundu = false;
    uint8_t sec[4] = { 0 };

    for (int b0 = 0; b0 <= 255 && !bulundu; ++b0) {
        for (int b1 = 0; b1 <= 255 && !bulundu; ++b1) {
            int64_t d64 = nEven ? (diff - (int64_t)b0 + (int64_t)b1)
                : (-diff - (int64_t)b0 + (int64_t)b1);
            if (d64 < -255 || d64 > 255) continue;
            int d = (int)d64;
            for (int b3 = 0; b3 <= 255; ++b3) {
                int b2 = b3 + d;
                if (b2 < 0 || b2 > 255) continue;
                if ((uint8_t)(b0 ^ b1 ^ b2 ^ b3) == xorFark) {
                    sec[0] = (uint8_t)b0; sec[1] = (uint8_t)b1;
                    sec[2] = (uint8_t)b2; sec[3] = (uint8_t)b3;
                    bulundu = true; break;
                }
            }
        }
    }
    if (!bulundu) return false;
    for (int i = 0; i < 4; ++i) dolgu.push_back(sec[i]);

    std::vector<uint8_t> test = veri;
    for (auto b : dolgu) test.push_back(b);
    uint8_t fX; uint32_t fA;
    HesaplaChecksum(test, fX, fA);
    return (fX == hedefXor && fA == hedefAlt);
}

// ---------------------------------------------------------------------------
// Sürücüyü %TEMP% altına indir (varsa tekrar indirme).
// ---------------------------------------------------------------------------
static bool SurucuIndir(std::wstring& ciktiYol) {
    wchar_t tmpDir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmpDir);
    ciktiYol = std::wstring(tmpDir) + L"ArasTheRiver.sys";

    // Zaten varsa tekrar indirme.
    DWORD attr = GetFileAttributesW(ciktiYol.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES) {
        std::wcout << L"[OK] Surucu zaten mevcut: " << ciktiYol << std::endl;
        return true;
    }

    const wchar_t* url =
        L"https://github.com/Arasswys/Iob-t-Unlocker/raw/refs/heads/main/ArasTheRiver.sys";

    std::wcout << L"[BILGI] Surucu indiriliyor..." << std::endl;

    HRESULT hr = URLDownloadToFileW(nullptr, url, ciktiYol.c_str(), 0, nullptr);
    if (FAILED(hr)) {
        std::wcerr << L"[HATA] Indirme basarisiz. HRESULT: 0x"
            << std::hex << hr << std::endl;
        return false;
    }

    std::wcout << L"[OK] Surucu indirildi: " << ciktiYol << std::endl;
    return true;
}

// ---------------------------------------------------------------------------
// Geçici sürücü oturumu (hizmet adı: ArasTheRiver).
// ---------------------------------------------------------------------------
class SurucuOturumu {
public:
    SurucuOturumu(const std::wstring& ad, const std::wstring& yol)
        : ad_(ad), yol_(yol), scm_(nullptr), svc_(nullptr) {
    }
    ~SurucuOturumu() { Kaldir(); }
    bool Yukle() {
        scm_ = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE);
        if (!scm_) return false;

        // Önce mevcut hizmeti açmayı dene.
        svc_ = OpenServiceW(scm_, ad_.c_str(),
            SERVICE_START | SERVICE_STOP | DELETE | SERVICE_QUERY_STATUS);
        if (svc_) {
            SERVICE_STATUS ss{};
            if (QueryServiceStatus(svc_, &ss) && ss.dwCurrentState == SERVICE_RUNNING) {
                return true; // zaten çalışıyor
            }
        }

        if (!svc_) {
            svc_ = CreateServiceW(scm_, ad_.c_str(), ad_.c_str(),
                SERVICE_START | SERVICE_STOP | DELETE,
                SERVICE_KERNEL_DRIVER, SERVICE_DEMAND_START,
                SERVICE_ERROR_IGNORE, yol_.c_str(),
                nullptr, nullptr, nullptr, nullptr, nullptr);
            if (!svc_) return false;
        }

        if (!StartServiceW(svc_, 0, nullptr)) {
            if (GetLastError() != ERROR_SERVICE_ALREADY_RUNNING) return false;
        }
        return true;
    }
    void Kaldir() {
        if (svc_) {
            SERVICE_STATUS ss{};
            ControlService(svc_, SERVICE_CONTROL_STOP, &ss);
            DeleteService(svc_);
            CloseServiceHandle(svc_);
            svc_ = nullptr;
        }
        if (scm_) { CloseServiceHandle(scm_); scm_ = nullptr; }
    }
private:
    std::wstring ad_, yol_;
    SC_HANDLE scm_, svc_;
};

// ---------------------------------------------------------------------------
// IOCTL gönderimi.
// ---------------------------------------------------------------------------
static int IoctlGonder(const Komut& k) {
    std::wstring surucuYolu;
    if (!SurucuIndir(surucuYolu)) {
        return 1;
    }

    // Sürücü ikilisi IObitUnlockerDevice cihaz adını taşır; hizmet adı
    // ArasTheRiver olsa da cihaz adı değişmez.
    const std::wstring cihazAdi = L"\\\\.\\IObitUnlockerDevice";
    const std::wstring hizmetAdi = L"ArasTheRiver";

    SurucuOturumu oturum(hizmetAdi, surucuYolu);
    if (!oturum.Yukle()) {
        std::wcerr << L"[HATA] Surucu yuklenemedi." << std::endl;
        return 1;
    }
    std::wcout << L"[OK] Surucu yuklendi (hizmet: " << hizmetAdi << L")." << std::endl;

    HANDLE hCihaz = CreateFileW(cihazAdi.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        0, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hCihaz == INVALID_HANDLE_VALUE) {
        std::wcerr << L"[HATA] Cihaz acilamadi: " << GetLastError() << std::endl;
        return 1;
    }
    std::wcout << L"[OK] Cihaz acildi." << std::endl;

    ULK_BUFFER tampon{};
    wcsncpy_s(tampon.SourcePath, 264, k.kaynak.c_str(), _TRUNCATE);
    if (k.ciftYol && !k.hedef.empty())
        wcsncpy_s(tampon.DestPath, 264, k.hedef.c_str(), _TRUNCATE);
    tampon.OperationType = (DWORD)k.islem;
    tampon.Flags = 0x3;

    std::wcout << L"[BILGI] Islem: " << (DWORD)k.islem
        << L"  Kaynak: " << k.kaynak;
    if (k.ciftYol) std::wcout << L"  Hedef: " << k.hedef;
    std::wcout << std::endl;

    DWORD donen = 0;
    BOOL ok = DeviceIoControl(hCihaz, 0x00222124,
        &tampon, sizeof(tampon),
        nullptr, 0, &donen, nullptr);
    if (ok) {
        std::wcout << L"[OK] Islem kabul edildi." << std::endl;
    }
    else {
        DWORD e = GetLastError();
        std::wcerr << L"[HATA] DeviceIoControl: " << e
            << L" (0x" << std::hex << e << L")" << std::endl;
        if (e == 2) {
            std::wcerr << L"       Dosya bulunamadi. Yolu kontrol edin." << std::endl;
        }
        else if (e == 3) {
            std::wcerr << L"       Yol bulunamadi." << std::endl;
        }
        else if (e == 87) {
            std::wcerr << L"       Gecersiz parametre. Checksum veya opcode hatasi." << std::endl;
        }
        else if (e == 123) {
            std::wcerr << L"       Gecersiz ad. Hedef yol tam yol olmalidir "
                L"(orn. C:\\hedef.txt)." << std::endl;
        }
    }
    CloseHandle(hCihaz);
    oturum.Kaldir();
    return ok ? 0 : 1;
}

// ---------------------------------------------------------------------------
// Argüman çözümleme.
// ---------------------------------------------------------------------------
static Komut ArgumanlariCoz(int argc, wchar_t* argv[]) {
    Komut k;
    if (argc < 3) return k;

    std::wstring flag = argv[1];

    if (flag == L"--delete") {
        k.islem = IslemTipi::Sil;  k.kaynak = argv[2]; k.ciftYol = false;
        k.gecerli = (argc == 3);
    }
    else if (flag == L"--unlock") {
        k.islem = IslemTipi::KilitAc; k.kaynak = argv[2]; k.ciftYol = false;
        k.gecerli = (argc == 3);
    }
    else if (flag == L"--rename") {
        // Güvenilirlik için move (3) olarak eşlenir.
        k.islem = IslemTipi::YenidenAd; k.kaynak = argv[2];
        if (argc >= 4) { k.hedef = argv[3]; k.ciftYol = true; }
        k.gecerli = (argc == 4);
    }
    else if (flag == L"--move") {
        k.islem = IslemTipi::Tasi; k.kaynak = argv[2];
        if (argc >= 4) { k.hedef = argv[3]; k.ciftYol = true; }
        k.gecerli = (argc == 4);
    }
    else if (flag == L"--copy") {
        k.islem = IslemTipi::Kopyala; k.kaynak = argv[2];
        if (argc >= 4) { k.hedef = argv[3]; k.ciftYol = true; }
        k.gecerli = (argc == 4);
    }

    return k;
}

// ---------------------------------------------------------------------------
// Kullanım metni (program adı argv[0]'dan alınır).
// ---------------------------------------------------------------------------
static void KullanimGoster(const wchar_t* exe) {
    std::wcerr << L"Kullanim:\n"
        << L"  " << exe << L" --delete \"C:\\d.txt\"\n"
        << L"  " << exe << L" --unlock \"C:\\d.txt\"\n"
        << L"  " << exe << L" --rename \"C:\\a.txt\" \"C:\\b.txt\"\n"
        << L"  " << exe << L" --move   \"C:\\a.txt\" \"D:\\b.txt\"\n"
        << L"  " << exe << L" --copy   \"C:\\a.txt\" \"D:\\b.txt\"\n"
        << L"\nCredits:\n"
        << L"  TikTok   : @arasswys\n"
        << L"  Instagram: @arasswys" << std::endl;
}

// ---------------------------------------------------------------------------
int wmain(int argc, wchar_t* argv[]) {
    if (argc < 2) {
        KullanimGoster(argv[0]);
        return 1;
    }

    std::wstring ilk = argv[1];
    if (ilk == L"--help" || ilk == L"-h" || ilk == L"/?") {
        KullanimGoster(argv[0]);
        return 0;
    }

    Komut k = ArgumanlariCoz(argc, argv);
    if (!k.gecerli) {
        KullanimGoster(argv[0]);
        return 1;
    }

    // 1. Kendi EXE'yi oku ve checksum'ları kontrol et.
    wchar_t selfBuf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, selfBuf, MAX_PATH);
    std::wstring selfPath = selfBuf;

    std::vector<uint8_t> veri;
    if (!Oku(selfPath, veri)) {
        std::wcerr << L"[HATA] Kendi EXE okunamadi." << std::endl;
        return 1;
    }

    uint8_t curXor; uint32_t curAlt;
    HesaplaChecksum(veri, curXor, curAlt);

    if (curXor == 0x2B && curAlt == 0x00A88677) {
        std::wcout << L"[OK] Checksum'lar zaten dogru, IOCTL gonderiliyor." << std::endl;
        return IoctlGonder(k);
    }

    // 2. Dolgu üret.
    std::vector<uint8_t> dolgu;
    if (!DolguUret(veri, dolgu)) {
        std::wcerr << L"[HATA] Checksum dolgusu uretilemedi." << std::endl;
        return 1;
    }
    std::wcout << L"[OK] Dolgu uretildi: " << dolgu.size() << L" bayt." << std::endl;

    // 3. Kendine yazmayı dene.
    std::vector<uint8_t> patched = veri;
    for (auto b : dolgu) patched.push_back(b);

    if (Yaz(selfPath, patched)) {
        std::wcout << L"[OK] Kendi EXE'ye yazildi." << std::endl;
        return IoctlGonder(k);
    }

    // 4. Kilitli: %TEMP% kopyası + spawn.
    std::wcout << L"[BILGI] Kendi EXE kilitli, gecici kopya olusturuluyor." << std::endl;

    wchar_t tmpDir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmpDir);
    std::wstring tmpPath = std::wstring(tmpDir) + L"iobit_patched.exe";

    if (!Yaz(tmpPath, patched)) {
        std::wcerr << L"[HATA] Gecici dosya yazilamadi: " << tmpPath << std::endl;
        return 1;
    }
    std::wcout << L"[OK] Gecici EXE: " << tmpPath << std::endl;

    std::wstring cmdLine = L"\"" + tmpPath + L"\"";
    for (int i = 1; i < argc; ++i) {
        cmdLine += L" \"";
        cmdLine += argv[i];
        cmdLine += L"\"";
    }
    std::vector<wchar_t> cmdBuf(cmdLine.begin(), cmdLine.end());
    cmdBuf.push_back(0);

    STARTUPINFOW si{ sizeof(si) };
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr,
        FALSE, 0, nullptr, nullptr, &si, &pi)) {
        std::wcerr << L"[HATA] Gecici EXE baslatilamadi: " << GetLastError() << std::endl;
        DeleteFileW(tmpPath.c_str());
        return 1;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD ec = 0;
    GetExitCodeProcess(pi.hProcess, &ec);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    DeleteFileW(tmpPath.c_str());
    return (int)ec;
}
