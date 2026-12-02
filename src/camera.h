#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct IMFSourceReader;
struct IMFMediaSource;
struct IMFSample;

// Imagem BGRX, de cima para baixo, sem padding entre linhas.
struct Frame {
    int width = 0;
    int height = 0;
    std::vector<uint32_t> pixels;
};

// Captura com Media Foundation numa thread própria. Enquanto está inativa a
// câmara fica libertada (LED apagado e disponível para outras aplicações).
class Camera {
public:
    // "notify" é chamado na thread de captura quando há imagem ou estado novo.
    Camera(int aspectW, int aspectH, std::function<void()> notify);
    ~Camera();
    Camera(const Camera&) = delete;
    Camera& operator=(const Camera&) = delete;

    bool Start();
    void SetActive(bool active);
    void SetMirrored(bool mirrored) { m_mirrored = mirrored; }

    // Termina a thread; devolve false se o driver não responder a tempo.
    bool Shutdown(DWORD timeoutMs);

    // Chama fn(frame, estado) com o lock adquirido. Sem imagem, frame.width é 0.
    template <typename Fn>
    void WithFrame(Fn&& fn) {
        std::lock_guard lock(m_mutex);
        fn(m_frame, m_status);
    }

private:
    struct Format {
        int width = 0;
        int height = 0;
        LONG stride = 0;
    };

    void ThreadMain();
    HRESULT CaptureSession();
    HRESULT OpenSource(IMFMediaSource** source);
    HRESULT ConfigureReader(IMFSourceReader* reader);
    HRESULT ReadFormat(IMFSourceReader* reader, Format& format);
    HRESULT ProcessSample(IMFSample* sample, const Format& format);
    void PublishFrame(const BYTE* scan0, LONG stride, const Format& format);
    void PublishStatus(const std::wstring& status);
    bool Running() const { return m_active && !m_quit; }

    const int m_aspectW;
    const int m_aspectH;
    std::function<void()> m_notify;

    std::thread m_thread;
    HANDLE m_wake = nullptr;
    std::atomic<bool> m_active{false};
    std::atomic<bool> m_quit{false};
    std::atomic<bool> m_mirrored{true};

    std::mutex m_mutex;
    Frame m_frame;
    std::wstring m_status;
    Frame m_back; // usado apenas pela thread de captura
};
