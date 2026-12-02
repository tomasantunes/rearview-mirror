#include "camera.h"

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <utility>

using Microsoft::WRL::ComPtr;

namespace {

constexpr DWORD kVideoStream = static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
constexpr DWORD kRetryMs = 2000;
constexpr wchar_t kPreferredCamera[] = L"UVC WebCam";
constexpr wchar_t kConnecting[] = L"A ligar a câmara…";

// Câmara ausente: erro próprio para não confundir com outros E_FAIL.
const HRESULT kNoCamera = HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);

std::wstring DescribeError(HRESULT hr) {
    if (hr == kNoCamera)
        return L"Nenhuma câmara encontrada";
    if (hr == E_ACCESSDENIED)
        return L"Acesso à câmara negado.\nVerifica Definições > Privacidade e segurança > Câmara";
    if (hr == MF_E_HW_MFT_FAILED_START_STREAMING ||
        hr == MF_E_VIDEO_RECORDING_DEVICE_PREEMPTED ||
        hr == HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION) ||
        hr == HRESULT_FROM_WIN32(ERROR_BUSY))
        return L"A câmara está a ser usada por outra aplicação";
    if (hr == MF_E_VIDEO_RECORDING_DEVICE_INVALIDATED)
        return L"A câmara foi desligada";

    wchar_t text[64];
    swprintf_s(text, L"Erro na câmara (0x%08X)", static_cast<unsigned>(hr));
    return text;
}

// Shutdown garante que o dispositivo é libertado em qualquer caminho de saída.
struct SourceGuard {
    IMFMediaSource* source;
    ~SourceGuard() { source->Shutdown(); }
};

} // namespace

Camera::Camera(int aspectW, int aspectH, std::function<void()> notify)
    : m_aspectW(aspectW), m_aspectH(aspectH), m_notify(std::move(notify)),
      m_status(kConnecting) {}

Camera::~Camera() {
    if (m_thread.joinable())
        Shutdown(INFINITE);
    if (m_wake)
        CloseHandle(m_wake);
}

bool Camera::Start() {
    m_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!m_wake)
        return false;
    m_thread = std::thread(&Camera::ThreadMain, this);
    return true;
}

void Camera::SetActive(bool active) {
    {
        std::lock_guard lock(m_mutex);
        if (m_active == active)
            return;
        m_active = active;
        // Não mostrar uma imagem antiga quando a janela for restaurada.
        m_frame.width = m_frame.height = 0;
        m_status = kConnecting;
    }
    SetEvent(m_wake);
}

bool Camera::Shutdown(DWORD timeoutMs) {
    if (!m_thread.joinable())
        return true;
    m_quit = true;
    SetEvent(m_wake);
    if (WaitForSingleObject(m_thread.native_handle(), timeoutMs) != WAIT_OBJECT_0)
        return false;
    m_thread.join();
    return true;
}

void Camera::ThreadMain() {
    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    HRESULT hrMf = SUCCEEDED(hrCom) ? MFStartup(MF_VERSION, MFSTARTUP_LITE) : hrCom;

    while (!m_quit) {
        if (!m_active) {
            WaitForSingleObject(m_wake, INFINITE);
            continue;
        }

        HRESULT hr = SUCCEEDED(hrMf) ? CaptureSession() : hrMf;
        if (Running()) {
            // Falhou: mostrar o motivo e voltar a tentar daqui a pouco.
            PublishStatus(DescribeError(FAILED(hr) ? hr : E_FAIL));
            WaitForSingleObject(m_wake, kRetryMs);
        }
    }

    if (SUCCEEDED(hrMf))
        MFShutdown();
    if (SUCCEEDED(hrCom))
        CoUninitialize();
}

HRESULT Camera::CaptureSession() {
    ComPtr<IMFMediaSource> source;
    HRESULT hr = OpenSource(&source);
    if (FAILED(hr))
        return hr;
    SourceGuard guard{source.Get()};

    ComPtr<IMFAttributes> attributes;
    if (FAILED(hr = MFCreateAttributes(&attributes, 1)))
        return hr;
    // Descodifica MJPG/YUY2/NV12 e converte para RGB32.
    if (FAILED(hr = attributes->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE)))
        return hr;

    ComPtr<IMFSourceReader> reader;
    if (FAILED(hr = MFCreateSourceReaderFromMediaSource(source.Get(), attributes.Get(), &reader)))
        return hr;

    Format format;
    if (FAILED(hr = ConfigureReader(reader.Get())) ||
        FAILED(hr = ReadFormat(reader.Get(), format)))
        return hr;

    while (Running()) {
        DWORD flags = 0;
        ComPtr<IMFSample> sample;
        if (FAILED(hr = reader->ReadSample(kVideoStream, 0, nullptr, &flags, nullptr, &sample)))
            return hr;
        if (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM))
            return MF_E_VIDEO_RECORDING_DEVICE_INVALIDATED;
        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
            if (FAILED(hr = ReadFormat(reader.Get(), format)))
                return hr;
        }
        if (sample && FAILED(hr = ProcessSample(sample.Get(), format)))
            return hr;
    }
    return S_OK;
}

HRESULT Camera::OpenSource(IMFMediaSource** source) {
    ComPtr<IMFAttributes> attributes;
    HRESULT hr = MFCreateAttributes(&attributes, 1);
    if (FAILED(hr))
        return hr;
    if (FAILED(hr = attributes->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                                        MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID)))
        return hr;

    IMFActivate** devices = nullptr;
    UINT32 count = 0;
    if (FAILED(hr = MFEnumDeviceSources(attributes.Get(), &devices, &count)))
        return hr;

    // Preferir a webcam integrada; na falta dela, a primeira disponível.
    UINT32 chosen = 0;
    for (UINT32 i = 0; i < count; ++i) {
        wchar_t* name = nullptr;
        UINT32 length = 0;
        if (FAILED(devices[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME,
                                                  &name, &length)))
            continue;
        const bool match = wcsstr(name, kPreferredCamera) != nullptr;
        CoTaskMemFree(name);
        if (match) {
            chosen = i;
            break;
        }
    }

    hr = count ? devices[chosen]->ActivateObject(IID_PPV_ARGS(source)) : kNoCamera;

    for (UINT32 i = 0; i < count; ++i)
        devices[i]->Release();
    CoTaskMemFree(devices);
    return hr;
}

HRESULT Camera::ConfigureReader(IMFSourceReader* reader) {
    const double target = static_cast<double>(m_aspectW) / m_aspectH;
    ComPtr<IMFMediaType> best;
    double bestCost = 0;

    // Escolher o modo fluido, com formato mais próximo do pedido (menos corte)
    // e com a menor resolução suficiente (menos CPU).
    for (DWORD i = 0;; ++i) {
        ComPtr<IMFMediaType> type;
        if (FAILED(reader->GetNativeMediaType(kVideoStream, i, &type)))
            break;

        GUID subtype{};
        UINT32 w = 0, h = 0, num = 0, den = 0;
        if (FAILED(type->GetGUID(MF_MT_SUBTYPE, &subtype)) ||
            (subtype != MFVideoFormat_MJPG && subtype != MFVideoFormat_YUY2 &&
             subtype != MFVideoFormat_NV12) ||
            FAILED(MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &w, &h)) || !w || !h)
            continue;
        MFGetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, &num, &den);
        const double fps = den ? static_cast<double>(num) / den : 0.0;

        double cost = std::abs(static_cast<double>(w) / h - target) * 100.0;
        cost += static_cast<double>(w) * h / 1e6;
        if (fps < 24.0)
            cost += 1000.0 - fps;
        if (w < 400 || h < 250)
            cost += 500.0;
        if (!best || cost < bestCost) {
            best = type;
            bestCost = cost;
        }
    }

    ComPtr<IMFMediaType> output;
    HRESULT hr = MFCreateMediaType(&output);
    if (FAILED(hr) ||
        FAILED(hr = output->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)) ||
        FAILED(hr = output->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32)))
        return hr;

    // O modo escolhido é só uma preferência: se falhar, usa-se o da câmara.
    if (best)
        reader->SetCurrentMediaType(kVideoStream, nullptr, best.Get());
    return reader->SetCurrentMediaType(kVideoStream, nullptr, output.Get());
}

HRESULT Camera::ReadFormat(IMFSourceReader* reader, Format& format) {
    ComPtr<IMFMediaType> type;
    HRESULT hr = reader->GetCurrentMediaType(kVideoStream, &type);
    if (FAILED(hr))
        return hr;

    UINT32 w = 0, h = 0;
    if (FAILED(hr = MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &w, &h)))
        return hr;
    if (w < 2 || h < 2 || w > 8192 || h > 8192)
        return MF_E_INVALIDMEDIATYPE;

    UINT32 rawStride = 0;
    LONG stride = 0;
    if (SUCCEEDED(type->GetUINT32(MF_MT_DEFAULT_STRIDE, &rawStride)))
        stride = static_cast<LONG>(rawStride); // negativo = imagem de baixo para cima
    else if (FAILED(hr = MFGetStrideForBitmapInfoHeader(MFVideoFormat_RGB32.Data1, w, &stride)))
        return hr;

    format.width = static_cast<int>(w);
    format.height = static_cast<int>(h);
    format.stride = stride;
    return S_OK;
}

HRESULT Camera::ProcessSample(IMFSample* sample, const Format& format) {
    ComPtr<IMFMediaBuffer> buffer;
    HRESULT hr = sample->GetBufferByIndex(0, &buffer);
    if (FAILED(hr))
        return hr;

    ComPtr<IMF2DBuffer> buffer2d;
    if (SUCCEEDED(buffer.As(&buffer2d))) {
        BYTE* scan0 = nullptr;
        LONG pitch = 0;
        if (FAILED(hr = buffer2d->Lock2D(&scan0, &pitch)))
            return hr;
        PublishFrame(scan0, pitch, format);
        buffer2d->Unlock2D();
        return S_OK;
    }

    BYTE* data = nullptr;
    DWORD length = 0;
    if (FAILED(hr = buffer->Lock(&data, nullptr, &length)))
        return hr;
    const LONG absStride = std::abs(format.stride);
    const ULONGLONG needed = static_cast<ULONGLONG>(absStride) * format.height;
    if (absStride >= format.width * 4 && length >= needed) {
        const BYTE* scan0 = format.stride >= 0
            ? data
            : data + static_cast<size_t>(absStride) * (format.height - 1);
        PublishFrame(scan0, format.stride, format);
    } else {
        hr = MF_E_BUFFERTOOSMALL;
    }
    buffer->Unlock();
    return hr;
}

void Camera::PublishFrame(const BYTE* scan0, LONG stride, const Format& format) {
    // Recorte central para a proporção pedida, sem deformar a imagem.
    int cropW = format.width;
    int cropH = MulDiv(cropW, m_aspectH, m_aspectW);
    if (cropH > format.height) {
        cropH = format.height;
        cropW = MulDiv(cropH, m_aspectW, m_aspectH);
    }
    const int x0 = (format.width - cropW) / 2;
    const int y0 = (format.height - cropH) / 2;
    const bool mirrored = m_mirrored;

    m_back.width = cropW;
    m_back.height = cropH;
    m_back.pixels.resize(static_cast<size_t>(cropW) * cropH);
    for (int y = 0; y < cropH; ++y) {
        const auto* src = reinterpret_cast<const uint32_t*>(
                              scan0 + static_cast<ptrdiff_t>(stride) * (y + y0)) + x0;
        uint32_t* dst = m_back.pixels.data() + static_cast<size_t>(y) * cropW;
        if (mirrored) {
            for (int x = 0; x < cropW; ++x)
                dst[x] = src[cropW - 1 - x];
        } else {
            memcpy(dst, src, static_cast<size_t>(cropW) * 4);
        }
    }

    {
        std::lock_guard lock(m_mutex);
        if (!m_active)
            return;
        std::swap(m_frame, m_back);
    }
    m_notify();
}

void Camera::PublishStatus(const std::wstring& status) {
    {
        std::lock_guard lock(m_mutex);
        if (!m_active)
            return;
        m_frame.width = m_frame.height = 0;
        m_status = status;
    }
    m_notify();
}
