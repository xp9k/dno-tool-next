#include "ui/cameras/decoderprobe.h"

#include <QDir>
#include <QFile>
#include <QLibrary>

#ifdef Q_OS_LINUX
#include <fcntl.h>
#include <unistd.h>
#endif

#ifdef Q_OS_WIN
#include <d3d11.h>
#include <dxgi.h>
#endif

namespace dno {

namespace {

#ifdef Q_OS_LINUX
DecoderProbe probeVaapi()
{
    // Те же шаги, что у vainfo: DRM-устройство видеокарты, драйвер libva, профили H.264.
    using GetDisplayDrm = void *(*)(int);
    using Initialize = int (*)(void *, int *, int *);
    using Terminate = int (*)(void *);
    using MaxProfiles = int (*)(void *);
    using QueryProfiles = int (*)(void *, int *, int *);
    using VendorString = const char *(*)(void *);
    QLibrary va(QStringLiteral("va"), 2);
    QLibrary vaDrm(QStringLiteral("va-drm"), 2);
    if (!va.load() || !vaDrm.load())
        return {false, QStringLiteral("не установлена библиотека libva")};
    auto getDisplay = reinterpret_cast<GetDisplayDrm>(vaDrm.resolve("vaGetDisplayDRM"));
    auto initialize = reinterpret_cast<Initialize>(va.resolve("vaInitialize"));
    auto terminate = reinterpret_cast<Terminate>(va.resolve("vaTerminate"));
    auto maxProfiles = reinterpret_cast<MaxProfiles>(va.resolve("vaMaxNumProfiles"));
    auto queryProfiles = reinterpret_cast<QueryProfiles>(va.resolve("vaQueryConfigProfiles"));
    auto vendorString = reinterpret_cast<VendorString>(va.resolve("vaQueryVendorString"));
    if (!getDisplay || !initialize || !terminate || !maxProfiles || !queryProfiles || !vendorString)
        return {false, QStringLiteral("библиотека libva неполная")};
    const QStringList nodes = QDir(QStringLiteral("/dev/dri")).entryList({QStringLiteral("renderD*")}, QDir::System);
    if (nodes.isEmpty())
        return {false, QStringLiteral("нет устройства видеокарты /dev/dri/renderD*")};
    QString lastError = QStringLiteral("драйвер VA-API не найден");
    for (const QString &node : nodes) {
        const int fd = ::open(QFile::encodeName(QStringLiteral("/dev/dri/") + node).constData(), O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            lastError = QStringLiteral("нет доступа к /dev/dri/%1").arg(node);
            continue;
        }
        void *display = getDisplay(fd);
        int major = 0;
        int minor = 0;
        if (!display || initialize(display, &major, &minor) != 0) {
            if (display)
                terminate(display);
            ::close(fd);
            continue;
        }
        const QString vendor = QString::fromUtf8(vendorString(display)).simplified();
        QList<int> profiles(qMax(0, maxProfiles(display)));
        int count = 0;
        const bool listed = !profiles.isEmpty() && queryProfiles(display, profiles.data(), &count) == 0;
        bool h264 = false;
        // VAProfileH264Main = 6, VAProfileH264High = 7, VAProfileH264ConstrainedBaseline = 13.
        for (int i = 0; listed && i < count; ++i)
            h264 = h264 || profiles[i] == 6 || profiles[i] == 7 || profiles[i] == 13;
        terminate(display);
        ::close(fd);
        if (h264)
            return {true, vendor};
        lastError = QStringLiteral("драйвер %1 не декодирует H.264").arg(vendor);
    }
    return {false, lastError};
}

DecoderProbe probeCuda()
{
    // NVDEC: libcuda (драйвер и видеокарта) и libnvcuvid (декодер, его загружает FFmpeg).
    using Init = int (*)(unsigned);
    using DeviceCount = int (*)(int *);
    QLibrary cuda(QStringLiteral("cuda"), 1);
    if (!cuda.load())
        return {false, QStringLiteral("не найдена библиотека драйвера NVIDIA libcuda")};
    auto init = reinterpret_cast<Init>(cuda.resolve("cuInit"));
    auto deviceCount = reinterpret_cast<DeviceCount>(cuda.resolve("cuDeviceGetCount"));
    int devices = 0;
    if (!init || !deviceCount || init(0) != 0 || deviceCount(&devices) != 0 || devices < 1)
        return {false, QStringLiteral("CUDA не видит видеокарту")};
    QLibrary nvcuvid(QStringLiteral("nvcuvid"), 1);
    if (!nvcuvid.load())
        return {false, QStringLiteral("не найдена библиотека декодера NVIDIA libnvcuvid")};
    return {true, QStringLiteral("NVIDIA")};
}
#endif

#ifdef Q_OS_WIN
DecoderProbe probeD3d11va()
{
    // Устройство Direct3D 11 с видеодекодером H.264 (тот, что берёт FFmpeg).
    using CreateDevice = HRESULT(WINAPI *)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL *,
                                           UINT, UINT, ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
    QLibrary library(QStringLiteral("d3d11"));
    auto create = reinterpret_cast<CreateDevice>(library.resolve("D3D11CreateDevice"));
    if (!create)
        return {false, QStringLiteral("нет Direct3D 11")};
    ID3D11Device *device = nullptr;
    if (FAILED(create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0,
                      D3D11_SDK_VERSION, &device, nullptr, nullptr))
        || !device)
        return {false, QStringLiteral("видеокарта или драйвер без видеодекодера Direct3D 11")};
    // Название видеокарты - для пояснения в окне.
    QString adapterName = QStringLiteral("Direct3D 11");
    IDXGIDevice *dxgi = nullptr;
    if (SUCCEEDED(device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void **>(&dxgi))) && dxgi) {
        IDXGIAdapter *adapter = nullptr;
        DXGI_ADAPTER_DESC desc;
        if (SUCCEEDED(dxgi->GetAdapter(&adapter)) && adapter) {
            if (SUCCEEDED(adapter->GetDesc(&desc)))
                adapterName = QString::fromWCharArray(desc.Description).simplified();
            adapter->Release();
        }
        dxgi->Release();
    }
    ID3D11VideoDevice *video = nullptr;
    bool h264 = false;
    if (SUCCEEDED(device->QueryInterface(__uuidof(ID3D11VideoDevice), reinterpret_cast<void **>(&video))) && video) {
        // D3D11_DECODER_PROFILE_H264_VLD_NOFGT.
        static const GUID h264Profile = {0x1b81be68, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
        const UINT count = video->GetVideoDecoderProfileCount();
        for (UINT i = 0; i < count && !h264; ++i) {
            GUID profile;
            h264 = SUCCEEDED(video->GetVideoDecoderProfile(i, &profile)) && IsEqualGUID(profile, h264Profile);
        }
        video->Release();
    }
    device->Release();
    if (!h264)
        return {false, QStringLiteral("видеодекодер Direct3D 11 не поддерживает H.264")};
    return {true, adapterName};
}
#endif

} // namespace

DecoderProbe probePreviewDecoder(const QString &value)
{
#ifdef Q_OS_LINUX
    if (value == QLatin1String("vaapi"))
        return probeVaapi();
    if (value == QLatin1String("cuda"))
        return probeCuda();
#endif
#ifdef Q_OS_WIN
    if (value == QLatin1String("d3d11va"))
        return probeD3d11va();
#endif
    return {true, QString()};
}

} // namespace dno
