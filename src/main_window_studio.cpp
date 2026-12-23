#include "ui_gfx.h"
#include "main_window.h"
#include "clip_trimmer.h"
#include "com_ptr.h"

#include <mfapi.h>
#include <mfplay.h>
#include <mfreadwrite.h>
#include <mfobjects.h>
#include <propvarutil.h>
#include <shobjidl.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace {

using ui::Gc;
using ui::FillRoundRect;
using ui::FillRoundRectGrad;
using ui::StrokeRoundRect;

struct StudioWaveDoneMsg {
    uint64_t gen = 0;
    bool isMusic = false;
    std::wstring path;
    std::vector<float> peaks;
};

struct StudioMpEventMsg {
    uint64_t gen = 0;
    int role = 0; // 0=V1 video, 1=music audio, 2=V1 mic audio, 3=V2 overlay video
    MFP_EVENT_TYPE type = MFP_EVENT_TYPE_PLAY;
};

std::wstring FormatSecTenths(double sec) {
    if (sec < 0.0) sec = 0.0;
    int totalTenths = static_cast<int>(std::lround(sec * 10.0));
    int mins = totalTenths / 600;
    int secs = (totalTenths / 10) % 60;
    int tenths = totalTenths % 10;
    wchar_t buf[32] = {};
    swprintf(buf, 32, L"%02d:%02d.%d", mins, secs, tenths);
    return buf;
}

std::wstring BaseNameNoExt(const std::wstring& path) {
    size_t sl = path.find_last_of(L"\\/");
    std::wstring fn = (sl != std::wstring::npos) ? path.substr(sl + 1) : path;
    size_t dot = fn.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0) return fn.substr(0, dot);
    return fn;
}

// Select specific audio track inside multi-track MP4 (or disable video on Mic-only player)
void SelectPreviewStreams(IMFPMediaItem* item, int targetAudioPos, bool keepVideo) {
    if (!item) return;
    DWORD nStreams = 0;
    if (FAILED(item->GetNumberOfStreams(&nStreams)) || nStreams == 0) return;
    std::vector<DWORD> audioStreams;
    for (DWORD si = 0; si < nStreams; ++si) {
        PROPVARIANT vt;
        PropVariantInit(&vt);
        if (SUCCEEDED(item->GetStreamAttribute(si, MF_MT_MAJOR_TYPE, &vt)) && vt.vt == VT_CLSID && vt.puuid) {
            if (*vt.puuid == MFMediaType_Audio) {
                audioStreams.push_back(si);
            } else if (*vt.puuid == MFMediaType_Video && !keepVideo) {
                item->SetStreamSelection(si, FALSE);
            }
        }
        PropVariantClear(&vt);
    }
    if (audioStreams.empty()) return;
    if (!keepVideo && targetAudioPos < 0) {
        for (DWORD asi : audioStreams) item->SetStreamSelection(asi, FALSE);
        return;
    }
    if (audioStreams.size() == 1) {
        item->SetStreamSelection(audioStreams[0], TRUE);
        return;
    }
    size_t chosenIdx = (targetAudioPos >= 0 && static_cast<size_t>(targetAudioPos) < audioStreams.size())
        ? static_cast<size_t>(targetAudioPos) : 0;
    DWORD chosenAudio = audioStreams[chosenIdx];
    for (DWORD asi : audioStreams) {
        item->SetStreamSelection(asi, asi == chosenAudio ? TRUE : FALSE);
    }
}

void ApplyPlayerRateSafe(IMFPMediaPlayer* player, float rate, float& appliedRate, bool* outRatePending = nullptr) {
    if (!player) return;
    if (appliedRate < 0.0f && std::abs(rate - 1.0f) <= 0.01f) {
        appliedRate = 1.0f;
        if (outRatePending) *outRatePending = false;
        return;
    }
    if (std::abs(rate - appliedRate) <= 0.001f) return;
    MFP_MEDIAPLAYER_STATE st = MFP_MEDIAPLAYER_STATE_EMPTY;
    const bool isPlayingNow = (SUCCEEDED(player->GetState(&st)) && st == MFP_MEDIAPLAYER_STATE_PLAYING);
    HRESULT hr = player->SetRate(rate);
    if (FAILED(hr)) {
        float minR = 0.5f, maxR = 1.0f;
        if (SUCCEEDED(player->GetSupportedRates(FALSE, &minR, &maxR)) && maxR >= 0.5f) {
            hr = player->SetRate(std::max(minR, std::min(maxR, rate)));
        }
    }
    appliedRate = rate;
    // Live SetRate while already PLAYING takes effect without Pause/Play gating;
    // only await RATE_SET before starting Play on a freshly loaded/paused player.
    if (outRatePending) *outRatePending = (!isPlayingNow && SUCCEEDED(hr));
}

template <typename ClipT>
void ComputeClipPreviewAudio(const ClipT& clip, float& outGameVol, bool& outGameMute,
                             float& outMicVol, bool& outMicMute, bool& outSplitMicPlayer) {
    // Keep a single MFPlay instance (mix stream) when Game == Mic <= 100%,
    // avoiding dual 1080p file handles / competing audio clocks at 1.5x/2.0x.
    const bool exactBalancedMix = clip.hasMultiTrack && clip.mixStreamPos >= 0 &&
                                  clip.gameVolPct == clip.micVolPct && clip.gameVolPct <= 100;
    outSplitMicPlayer = clip.hasMultiTrack && !exactBalancedMix && clip.gameStreamPos >= 0 && clip.micStreamPos >= 0;
    if (outSplitMicPlayer) {
        int maxP = std::max(100, std::max(clip.gameVolPct, clip.micVolPct));
        float norm = 100.0f / static_cast<float>(maxP);
        outGameMute = (clip.gameVolPct <= 0);
        outMicMute = (clip.micVolPct <= 0);
        outGameVol = std::max(0.0f, std::min(1.0f, (static_cast<float>(clip.gameVolPct) * norm) / 100.0f));
        outMicVol = std::max(0.0f, std::min(1.0f, (static_cast<float>(clip.micVolPct) * norm) / 100.0f));
    } else {
        outGameMute = (clip.gameVolPct <= 0);
        outGameVol = std::max(0.0f, std::min(1.0f, static_cast<float>(clip.gameVolPct) / 100.0f));
        outMicMute = true;
        outMicVol = 0.0f;
    }
}

LRESULT CALLBACK StudioVideoHostProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* mw = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_NCHITTEST: {
            if (mw && mw->Hwnd()) {
                POINT pt{ static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) };
                ScreenToClient(mw->Hwnd(), &pt);
                RECT cli{};
                GetClientRect(mw->Hwnd(), &cli);
                if (mw->StudioHitTestStageHandle(pt.x, pt.y, cli.right, cli.bottom) != 0) {
                    return HTTRANSPARENT;
                }
            }
            break;
        }
        case WM_SIZE:
            if (mw && mw->IsStudioVideoReady()) mw->StudioVideoHostUpdate();
            return 0;
        case WM_PAINT: {
            if (mw && mw->IsStudioVideoReady()) {
                ValidateRect(hwnd, nullptr);
                mw->StudioVideoHostUpdate();
                return 0;
            }
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            HBRUSH br = CreateSolidBrush(RGB(6, 8, 14));
            FillRect(hdc, &rc, br);
            DeleteObject(br);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_LBUTTONDOWN:
            if (mw) SendMessageW(mw->Hwnd(), WM_COMMAND, MAKEWPARAM(ui::BTN_STU_PLAYPAUSE, 0), 0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK StudioOverlayHostProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* mw = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_NCHITTEST:
            return HTTRANSPARENT; // Stage click/drag/corner resize flows seamlessly to MainWindow
        case WM_SIZE:
            if (mw && mw->IsStudioOverlayReady()) mw->StudioOverlayHostUpdate();
            return 0;
        case WM_PAINT: {
            if (mw && mw->IsStudioOverlayReady()) {
                ValidateRect(hwnd, nullptr);
                mw->StudioOverlayHostUpdate();
                return 0;
            }
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            HBRUSH br = CreateSolidBrush(RGB(10, 14, 24));
            FillRect(hdc, &rc, br);
            DeleteObject(br);
            EndPaint(hwnd, &ps);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

struct StudioGeometry {
    int leftW = 0;
    int topH = 0;
    int timelineTop = 0;
    int toolY = 0;
    int toolRow1H = 0;
    int toolRow2Y = 0;
    int toolRow2H = 0;
    int toolH = 0;
    int rulerH = 0;
    int v2Top = 0, v2H = 0;
    int v1Top = 0, v1H = 0;
    int a1Top = 0, a1H = 0;
    int m1Top = 0, m1H = 0;
    int hdrW = 0;
    RECT stageRc{};
    RECT tlViewRc{};
    RECT rulerRc{};
    RECT gameSlRc{};
    RECT micSlRc{};
    RECT musSlRc{};
};

StudioGeometry CalcStudioGeom(int cw, int ch, int dpi) {
    auto S = [dpi](int px) { return MulDiv(px, dpi, 96); };
    StudioGeometry gm;
    gm.leftW = S(246);
    gm.topH = S(48);
    int tlH = std::max(S(218), std::min(S(276), (ch * 36) / 100));
    gm.timelineTop = std::max(S(276), ch - tlH);
    gm.toolRow1H = S(36);
    gm.toolRow2H = S(34);
    gm.toolH = gm.toolRow1H + gm.toolRow2H;
    gm.toolY = gm.timelineTop - gm.toolH;
    gm.toolRow2Y = gm.toolY + gm.toolRow1H;
    gm.rulerH = S(22);
    gm.hdrW = S(118);

    int tracksAvail = std::max(S(168), ch - gm.timelineTop - gm.rulerH - S(16));
    gm.v2H = std::max(S(36), (tracksAvail * 22) / 100);
    gm.v1H = std::max(S(44), (tracksAvail * 31) / 100);
    gm.a1H = std::max(S(36), (tracksAvail * 23) / 100);
    gm.m1H = std::max(S(38), tracksAvail - gm.v2H - gm.v1H - gm.a1H - S(12));
    gm.v2Top = gm.timelineTop + gm.rulerH + S(3);
    gm.v1Top = gm.v2Top + gm.v2H + S(4);
    gm.a1Top = gm.v1Top + gm.v1H + S(4);
    gm.m1Top = gm.a1Top + gm.a1H + S(4);

    gm.stageRc = RECT{ gm.leftW + S(10), gm.topH + S(6), cw - S(10), gm.toolY - S(6) };
    gm.tlViewRc = RECT{ gm.hdrW + S(8), gm.timelineTop, cw - S(6), ch - S(4) };
    gm.rulerRc = RECT{ gm.hdrW + S(8), gm.timelineTop, cw - S(6), gm.timelineTop + gm.rulerH };

    // Audio mixer sliders cleanly placed in dedicated Row 2 with zero overlap at 920px+ width
    int slTop = gm.toolRow2Y + S(9);
    int slBot = gm.toolRow2Y + S(25);
    int gx = gm.leftW + S(176);
    gm.gameSlRc = RECT{ gx, slTop, gx + S(116), slBot };
    int mx = gm.gameSlRc.right + S(114);
    gm.micSlRc = RECT{ mx, slTop, mx + S(116), slBot };
    gm.musSlRc = RECT{ gm.leftW + S(136), slTop, gm.leftW + S(276), slBot };
    return gm;
}

constexpr double kStudioMinPxPerSec = 0.25; // allows ~65+ minutes visible at once when zoomed out
constexpr double kStudioMaxPxPerSec = 220.0;

RECT CalcStageCanvasRect(const StudioGeometry& gm, bool vertical916, int dpi) {
    auto S = [dpi](int px) { return MulDiv(px, dpi, 96); };
    int availW = std::max(S(240), static_cast<int>(gm.stageRc.right - gm.stageRc.left) - S(16));
    int availH = std::max(S(140), static_cast<int>(gm.stageRc.bottom - gm.stageRc.top) - S(12));
    int vw = vertical916 ? (availH * 9) / 16 : availW;
    int vh = vertical916 ? availH : (vw * 9) / 16;
    if (!vertical916 && vh > availH) { vh = availH; vw = (vh * 16) / 9; }
    if (vertical916 && vw > availW) { vw = availW; vh = (vw * 16) / 9; }
    int vx = gm.stageRc.left + (static_cast<int>(gm.stageRc.right - gm.stageRc.left) - vw) / 2;
    int vy = gm.stageRc.top + (static_cast<int>(gm.stageRc.bottom - gm.stageRc.top) - vh) / 2;
    return RECT{ vx, vy, vx + vw, vy + vh };
}

MontageFrameSpec ResolveFrameAt(const std::vector<MontageFrameSpec>& frames, double tlSec, int* outIdx = nullptr) {
    if (outIdx) *outIdx = -1;
    for (int i = static_cast<int>(frames.size()) - 1; i >= 0; --i) {
        const auto& f = frames[static_cast<size_t>(i)];
        if (tlSec >= f.startSec - 1e-6 && tlSec <= f.endSec + 1e-6) {
            if (outIdx) *outIdx = i;
            return f;
        }
    }
    return MontageFrameSpec{};
}

RECT CalcVideoSubRect(RECT canvasRc, const MontageFrameSpec& f) {
    int cw = std::max<int>(16, canvasRc.right - canvasRc.left);
    int ch = std::max<int>(16, canvasRc.bottom - canvasRc.top);
    double sc = std::max(0.20, std::min(1.0, f.scale));
    if (sc >= 0.995) return canvasRc;
    int fw = std::max(24, static_cast<int>(std::lround(cw * sc)));
    int fh = std::max(24, static_cast<int>(std::lround(ch * sc)));
    int fx = canvasRc.left + static_cast<int>(std::lround(cw * f.centerX - fw * 0.5));
    int fy = canvasRc.top + static_cast<int>(std::lround(ch * f.centerY - fh * 0.5));
    fx = std::max<int>(canvasRc.left, std::min<int>(canvasRc.right - fw, fx));
    fy = std::max<int>(canvasRc.top, std::min<int>(canvasRc.bottom - fh, fy));
    return RECT{ fx, fy, fx + fw, fy + fh };
}

template <typename T>
inline double ClipOutDur(const T& c) {
    return std::max(0.1, c.trimEndSec - c.trimStartSec) / std::max(0.5, c.speed);
}

struct StudioFxPreset {
    MontageTransitionType type;
    const wchar_t* glyph;
    const wchar_t* title;
    const wchar_t* shortName;
    const wchar_t* desc;
    double defaultDurSec;
    uint8_t r, g, b;
};

constexpr StudioFxPreset kStudioFxPresets[] = {
    { MontageTransitionType::FlashWhite,  L"✦", L"Beyaz Flaş",    L"Flaş",   L"Vuruş anı parlak flaş",    0.45,  56, 189, 248 },
    { MontageTransitionType::ZoomPunch,   L"◎", L"Zoom Darbe",    L"Zoom",   L"Merkeze ani yakınlaşma",   0.50,  59, 130, 246 },
    { MontageTransitionType::GlitchShake, L"≈", L"Glitch / Sars", L"Glitch", L"Renk kayması + sarsıntı",  0.45, 236,  72, 153 },
    { MontageTransitionType::FadeBlack,   L"◐", L"Karartma",      L"Karart", L"Siyaha yumuşak kararma",   0.60, 129, 140, 248 },
    { MontageTransitionType::SlideWipe,   L"◫", L"Perde Geçişi",  L"Perde",  L"Yatay sinematik perde",    0.55,  16, 185, 129 },
};
constexpr int kNumStudioFxPresets = static_cast<int>(sizeof(kStudioFxPresets) / sizeof(kStudioFxPresets[0]));

const StudioFxPreset& GetFxPreset(MontageTransitionType t) {
    for (const auto& p : kStudioFxPresets) {
        if (p.type == t) return p;
    }
    return kStudioFxPresets[0];
}

} // namespace

class MainWindow::StudioMpCallback : public IMFPMediaPlayerCallback {
public:
    StudioMpCallback(HWND notifyHwnd, uint64_t gen, int role)
        : notifyHwnd_(notifyHwnd), gen_(gen), role_(role) {}

    void Detach() { alive_.store(false); notifyHwnd_ = nullptr; }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFPMediaPlayerCallback)) {
            *ppv = static_cast<IMFPMediaPlayerCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&ref_)); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&ref_));
        if (r == 0) delete this;
        return r;
    }

    void STDMETHODCALLTYPE OnMediaPlayerEvent(MFP_EVENT_HEADER* pEventHeader) override {
        if (!pEventHeader || !alive_.load() || !notifyHwnd_) return;
        auto* m = new StudioMpEventMsg{ gen_, role_, pEventHeader->eEventType };
        if (!PostMessageW(notifyHwnd_, ui::WM_MW_STUDIO_VIDEO_EV, 0, reinterpret_cast<LPARAM>(m))) {
            delete m;
        }
    }

private:
    virtual ~StudioMpCallback() = default;
    volatile LONG ref_ = 1;
    HWND notifyHwnd_;
    uint64_t gen_;
    int role_;
    std::atomic<bool> alive_{true};
};

double MainWindow::StudioTotalDuration() const {
    double maxEnd = 0.0;
    for (const auto& c : studioClips_) {
        maxEnd = std::max(maxEnd, std::max(0.0, c.timelineStartSec) + ClipOutDur(c));
    }
    for (const auto& c : studioOverlayClips_) {
        maxEnd = std::max(maxEnd, std::max(0.0, c.timelineStartSec) + ClipOutDur(c));
    }
    return maxEnd;
}

bool MainWindow::MapTimelineToOverlayClip(double tlSec, int& outIdx, double& outLocalSec, double& outClipStartSec) const {
    outIdx = -1;
    outLocalSec = 0.0;
    outClipStartSec = 0.0;
    if (studioOverlayClips_.empty()) return false;
    for (int i = static_cast<int>(studioOverlayClips_.size()) - 1; i >= 0; --i) {
        const auto& c = studioOverlayClips_[static_cast<size_t>(i)];
        double cStart = std::max(0.0, c.timelineStartSec);
        double outDur = ClipOutDur(c);
        double cEnd = cStart + outDur;
        if (tlSec >= cStart - 1e-6 && tlSec <= cEnd + 1e-6) {
            double relOut = std::max(0.0, std::min(outDur, tlSec - cStart));
            outIdx = i;
            outClipStartSec = cStart;
            outLocalSec = std::max(c.trimStartSec, std::min(c.trimEndSec, c.trimStartSec + relOut * c.speed));
            return true;
        }
    }
    return false;
}

bool MainWindow::MapTimelineToClip(double tlSec, int& outIdx, double& outLocalSec, double& outClipStartSec) const {
    outIdx = -1;
    outLocalSec = 0.0;
    outClipStartSec = 0.0;
    if (studioClips_.empty()) return false;
    for (size_t i = 0; i < studioClips_.size(); ++i) {
        const auto& c = studioClips_[i];
        double cStart = std::max(0.0, c.timelineStartSec);
        double outDur = ClipOutDur(c);
        double cEnd = cStart + outDur;
        if (tlSec >= cStart - 1e-6 &&
            (tlSec < cEnd - 1e-6 || (i + 1 == studioClips_.size() && tlSec <= cEnd + 1e-6))) {
            double relOut = std::max(0.0, std::min(outDur, tlSec - cStart));
            outIdx = static_cast<int>(i);
            outClipStartSec = cStart;
            outLocalSec = std::max(c.trimStartSec, std::min(c.trimEndSec, c.trimStartSec + relOut * c.speed));
            return true;
        }
    }
    return false;
}

void MainWindow::StudioFitZoomToView(int cw, int ch) {
    if (cw <= 0 || ch <= 0) return;
    const StudioGeometry gm = CalcStudioGeom(cw, ch, static_cast<int>(dpi_));
    double dur = std::max(4.0, StudioTotalDuration());
    double availW = std::max(120.0, static_cast<double>(gm.tlViewRc.right - gm.tlViewRc.left - S(44)));
    studioPxPerSec_ = std::max(kStudioMinPxPerSec, std::min(160.0, availW / dur));
    studioTimelineScrollSec_ = 0.0;
    studioLayerValid_ = false;
    studioPlayheadFastTick_ = false;
}

bool MainWindow::StudioHitTestTrimEdge(int mx, int my, int cw, int ch,
                                       int& outKind, int& outIdx, int& outSide, double& outAccSec) const {
    outKind = 0;
    outIdx = -1;
    outSide = 0;
    outAccSec = 0.0;
    if (!studioOpen_ || trimBusy_ || cw <= 0 || ch <= 0) return false;
    const StudioGeometry gm = CalcStudioGeom(cw, ch, static_cast<int>(dpi_));
    auto S = [&](int px) { return MulDiv(px, static_cast<int>(dpi_), 96); };
    if (mx < gm.tlViewRc.left - S(10) || mx > gm.tlViewRc.right + S(14)) return false;

    auto secToX = [&](double s) {
        return static_cast<int>(std::lround(gm.tlViewRc.left + (s - studioTimelineScrollSec_) * studioPxPerSec_));
    };

    if (my >= gm.v1Top - S(2) && my <= gm.a1Top + gm.a1H && !studioClips_.empty()) {
        for (size_t i = 0; i < studioClips_.size(); ++i) {
            const auto& c = studioClips_[i];
            double cStart = std::max(0.0, c.timelineStartSec);
            double outDur = ClipOutDur(c);
            double prevEnd = (i > 0) ? (std::max(0.0, studioClips_[i - 1].timelineStartSec) + ClipOutDur(studioClips_[i - 1])) : 0.0;
            bool hasGapLeft = (i == 0) || (cStart > prevEnd + 0.02);
            bool hasGapRight = (i + 1 == studioClips_.size()) || (studioClips_[i + 1].timelineStartSec > cStart + outDur + 0.02);

            int x0 = secToX(cStart);
            int x1 = secToX(cStart + outDur);
            int visX1 = std::max(x0 + S(16), x1);
            int w = visX1 - x0;
            int handleW = std::min<int>(S(11), std::max<int>(S(6), w / 3));
            int leftMin = hasGapLeft ? (x0 - S(9)) : x0;
            int leftMax = std::min(x0 + handleW, (x0 + visX1) / 2);
            int rightMin = std::max(visX1 - handleW, (x0 + visX1) / 2 + 1);
            int rightMax = hasGapRight ? (visX1 + S(12)) : (visX1 - 1);
            if (x0 >= gm.tlViewRc.left - S(10) && x0 <= gm.tlViewRc.right + S(10) &&
                mx >= leftMin && mx <= leftMax) {
                outKind = 1;
                outIdx = static_cast<int>(i);
                outSide = -1;
                outAccSec = cStart;
                return true;
            }
            if (visX1 >= gm.tlViewRc.left - S(8) && visX1 <= gm.tlViewRc.right + S(14) &&
                mx >= rightMin && mx <= rightMax) {
                outKind = 1;
                outIdx = static_cast<int>(i);
                outSide = +1;
                outAccSec = cStart;
                return true;
            }
        }
    }

    if (my >= gm.v2Top - S(2) && my <= gm.v2Top + gm.v2H && !studioOverlayClips_.empty()) {
        for (int i = static_cast<int>(studioOverlayClips_.size()) - 1; i >= 0; --i) {
            const auto& c = studioOverlayClips_[static_cast<size_t>(i)];
            double cStart = std::max(0.0, c.timelineStartSec);
            double outDur = ClipOutDur(c);
            int x0 = secToX(cStart);
            int x1 = secToX(cStart + outDur);
            int visX1 = std::max(x0 + S(16), x1);
            int w = visX1 - x0;
            int handleW = std::min<int>(S(11), std::max<int>(S(6), w / 3));
            if (x0 >= gm.tlViewRc.left - S(10) && x0 <= gm.tlViewRc.right + S(10) &&
                mx >= x0 - S(8) && mx <= std::min(x0 + handleW, (x0 + visX1) / 2)) {
                outKind = 3;
                outIdx = i;
                outSide = -1;
                outAccSec = cStart;
                return true;
            }
            if (visX1 >= gm.tlViewRc.left - S(8) && visX1 <= gm.tlViewRc.right + S(14) &&
                mx >= std::max(visX1 - handleW, (x0 + visX1) / 2 + 1) && mx <= visX1 + S(10)) {
                outKind = 3;
                outIdx = i;
                outSide = +1;
                outAccSec = cStart;
                return true;
            }
        }
    }

    if (my >= gm.m1Top && my <= gm.m1Top + gm.m1H && !studioMusic_.empty()) {
        for (size_t i = 0; i < studioMusic_.size(); ++i) {
            const auto& m = studioMusic_[i];
            int x0 = secToX(m.timelineStartSec);
            int x1 = secToX(m.timelineStartSec + m.durationSec);
            int w = x1 - x0;
            int handleW = (w >= S(16)) ? std::min<int>(S(10), std::max<int>(S(5), w / 3)) : 0;
            if (handleW > 0) {
                if (mx >= x0 - S(4) && mx <= x0 + handleW) {
                    outKind = 2;
                    outIdx = static_cast<int>(i);
                    outSide = -1;
                    outAccSec = m.timelineStartSec;
                    return true;
                }
                if (mx >= x1 - handleW && mx <= x1 + S(4)) {
                    outKind = 2;
                    outIdx = static_cast<int>(i);
                    outSide = +1;
                    outAccSec = m.timelineStartSec;
                    return true;
                }
            }
        }
    }
    return false;
}

int MainWindow::StudioHitTestClipBody(int mx, int my, int cw, int ch) const {
    if (!studioOpen_ || trimBusy_ || cw <= 0 || ch <= 0) return -1;
    const StudioGeometry gm = CalcStudioGeom(cw, ch, static_cast<int>(dpi_));
    if (mx < gm.tlViewRc.left || mx > gm.tlViewRc.right) return -1;
    auto secToX = [&](double s) {
        return static_cast<int>(std::lround(gm.tlViewRc.left + (s - studioTimelineScrollSec_) * studioPxPerSec_));
    };
    if (my >= gm.v2Top && my <= gm.v2Top + gm.v2H && !studioOverlayClips_.empty()) {
        for (int i = static_cast<int>(studioOverlayClips_.size()) - 1; i >= 0; --i) {
            const auto& c = studioOverlayClips_[static_cast<size_t>(i)];
            double cStart = std::max(0.0, c.timelineStartSec);
            double outDur = ClipOutDur(c);
            int x0 = secToX(cStart);
            int visX1 = std::max(x0 + S(16), secToX(cStart + outDur));
            if (mx >= x0 && mx <= visX1) return i;
        }
        return -1;
    }
    if (studioClips_.empty() || my < gm.v1Top || my > gm.a1Top + gm.a1H) return -1;
    for (size_t i = 0; i < studioClips_.size(); ++i) {
        const auto& c = studioClips_[i];
        double cStart = std::max(0.0, c.timelineStartSec);
        double outDur = ClipOutDur(c);
        int x0 = secToX(cStart);
        int x1 = secToX(cStart + outDur);
        int visX1 = std::max(x0 + S(16), x1);
        if (mx >= x0 && mx <= visX1) return static_cast<int>(i);
    }
    return -1;
}

int MainWindow::StudioHitTestTransition(int mx, int my, int cw, int ch) const {
    if (!studioOpen_ || trimBusy_ || cw <= 0 || ch <= 0 || studioTransitions_.empty()) return -1;
    const StudioGeometry gm = CalcStudioGeom(cw, ch, static_cast<int>(dpi_));
    if (mx < gm.tlViewRc.left - S(10) || mx > gm.tlViewRc.right + S(12)) return -1;
    if (my < gm.v1Top - S(3) || my > gm.v1Top + S(20)) return -1;
    auto secToX = [&](double s) {
        return static_cast<int>(std::lround(gm.tlViewRc.left + (s - studioTimelineScrollSec_) * studioPxPerSec_));
    };
    for (int i = static_cast<int>(studioTransitions_.size()) - 1; i >= 0; --i) {
        const auto& tr = studioTransitions_[static_cast<size_t>(i)];
        int cx = secToX(tr.timelineSec);
        int x0 = secToX(std::max(0.0, tr.timelineSec - tr.durationSec * 0.5));
        int x1 = secToX(tr.timelineSec + tr.durationSec * 0.5);
        int hitL = std::min(x0, cx - S(32));
        int hitR = std::max(x1, cx + S(32));
        if (mx >= hitL && mx <= hitR) return i;
    }
    return -1;
}

void MainWindow::StudioAddTransition(MontageTransitionType type) {
    if (trimBusy_) return;
    double targetSec = std::max(0.0, studioPlayheadSec_);
    for (const auto& c : studioClips_) {
        double cs = std::max(0.0, c.timelineStartSec);
        double ce = cs + ClipOutDur(c);
        if (std::abs(targetSec - cs) <= 0.25) { targetSec = cs; break; }
        if (std::abs(targetSec - ce) <= 0.25) { targetSec = ce; break; }
    }
    double maxTl = std::max(2.0, StudioTotalDuration());
    for (int step = 0; step < 6; ++step) {
        bool nearExisting = false;
        for (const auto& ex : studioTransitions_) {
            if (std::abs(ex.timelineSec - targetSec) < 0.15) {
                nearExisting = true;
                break;
            }
        }
        if (!nearExisting) break;
        targetSec = std::min(maxTl, targetSec + 0.55);
    }
    const StudioFxPreset& preset = GetFxPreset(type);
    StudioTransitionItem item;
    item.type = type;
    item.timelineSec = targetSec;
    item.durationSec = preset.defaultDurSec;
    studioTransitions_.push_back(item);
    studioSelFx_ = static_cast<int>(studioTransitions_.size()) - 1;
    studioSelClip_ = -1;
    studioSelOverlay_ = -1;
    studioSelMusic_ = -1;
    studioSelFrame_ = -1;
    SetFooterMessage(std::wstring(L"Efekt eklendi: ") + preset.title + L" — Üst şeritten sürükleyip istediğiniz saniyeye koyabilirsiniz.");
    studioLayerValid_ = false;
    studioPlayheadFastTick_ = false;
    SyncStudioFxOverlay();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

bool MainWindow::StudioHitTestFrameBar(int mx, int my, int cw, int ch, int& outIdx, int& outSide) const {
    outIdx = -1;
    outSide = 0;
    if (!studioOpen_ || trimBusy_ || cw <= 0 || ch <= 0 || studioFrames_.empty()) return false;
    const StudioGeometry gm = CalcStudioGeom(cw, ch, static_cast<int>(dpi_));
    if (mx < gm.tlViewRc.left - S(10) || mx > gm.tlViewRc.right + S(12)) return false;
    if (my < gm.v1Top + gm.v1H - S(16) || my > gm.v1Top + gm.v1H + S(2)) return false;
    auto secToX = [&](double s) {
        return static_cast<int>(std::lround(gm.tlViewRc.left + (s - studioTimelineScrollSec_) * studioPxPerSec_));
    };
    for (int i = static_cast<int>(studioFrames_.size()) - 1; i >= 0; --i) {
        const auto& f = studioFrames_[static_cast<size_t>(i)];
        if (f.scale >= 0.995) continue;
        int x0 = secToX(f.startSec);
        int x1 = secToX(f.endSec);
        int visX1 = std::max(x0 + S(18), x1);
        int w = visX1 - x0;
        int handleW = std::min<int>(S(10), std::max<int>(S(5), w / 3));
        if (mx >= x0 - S(5) && mx <= x0 + handleW) {
            outIdx = i;
            outSide = -1;
            return true;
        }
        if (mx >= visX1 - handleW && mx <= visX1 + S(6)) {
            outIdx = i;
            outSide = +1;
            return true;
        }
        if (mx >= x0 && mx <= visX1) {
            outIdx = i;
            outSide = 0;
            return true;
        }
    }
    return false;
}

int MainWindow::StudioHitTestStageHandle(int mx, int my, int cw, int ch) const {
    if (!studioOpen_ || trimBusy_ || (studioClips_.empty() && studioOverlayClips_.empty()) || cw <= 0 || ch <= 0) return 0;

    const StudioGeometry gm = CalcStudioGeom(cw, ch, static_cast<int>(dpi_));
    const RECT canvasRc = CalcStageCanvasRect(gm, studioVertical916_, static_cast<int>(dpi_));

    int ovIdx = -1;
    double ovLoc = 0.0, ovStart = 0.0;
    if (MapTimelineToOverlayClip(studioPlayheadSec_, ovIdx, ovLoc, ovStart) && ovIdx >= 0) {
        const auto& ov = studioOverlayClips_[static_cast<size_t>(ovIdx)];
        MontageFrameSpec ovFrm{};
        ovFrm.centerX = ov.pipCenterX;
        ovFrm.centerY = ov.pipCenterY;
        ovFrm.scale = ov.pipScale;
        const RECT oRc = CalcVideoSubRect(canvasRc, ovFrm);
        const int arm = std::min<int>(S(14), std::max<int>(S(7), (oRc.right - oRc.left) / 4));
        auto nearOv = [&](int cx, int cy) { return std::abs(mx - cx) <= arm && std::abs(my - cy) <= arm; };
        if (nearOv(oRc.right, oRc.bottom)) return 104;
        if (nearOv(oRc.left, oRc.top))     return 101;
        if (nearOv(oRc.right, oRc.top))    return 102;
        if (nearOv(oRc.left, oRc.bottom))  return 103;
        if (mx >= oRc.left && mx <= oRc.right && my >= oRc.top && my <= oRc.bottom) {
            return 105; // Move/click V2 overlay box
        }
    }

    int tmpIdx = -1;
    double tmpLoc = 0.0, tmpStart = 0.0;
    if (!MapTimelineToClip(studioPlayheadSec_, tmpIdx, tmpLoc, tmpStart)) return 0;

    const MontageFrameSpec f = ResolveFrameAt(studioFrames_, studioPlayheadSec_);
    const RECT vRc = CalcVideoSubRect(canvasRc, f);

    const int arm = std::min<int>(S(14), std::max<int>(S(7), (vRc.right - vRc.left) / 4));
    auto nearPt = [&](int cx, int cy) {
        return std::abs(mx - cx) <= arm && std::abs(my - cy) <= arm;
    };
    if (nearPt(vRc.right, vRc.bottom)) return 4; // BR (prioritized!)
    if (nearPt(vRc.left, vRc.top))     return 1; // TL
    if (nearPt(vRc.right, vRc.top))    return 2; // TR
    if (nearPt(vRc.left, vRc.bottom))  return 3; // BL

    if (f.scale < 0.995 && mx >= vRc.left && mx <= vRc.right && my >= vRc.top && my <= vRc.bottom) {
        return 5; // Move shrunk frame inside canvas
    }
    return 0;
}

void MainWindow::StudioTrimClipEdgeToPlayhead(bool leftEdge) {
    if (trimBusy_ || studioClips_.empty()) return;
    int idx = -1;
    double localSec = 0.0, clipStartOut = 0.0;
    if (!MapTimelineToClip(studioPlayheadSec_, idx, localSec, clipStartOut) || idx < 0) return;
    auto& c = studioClips_[static_cast<size_t>(idx)];
    if (leftEdge) {
        if (localSec <= c.trimStartSec + 0.05 || localSec >= c.trimEndSec - 0.25) {
            SetFooterMessage(L"Baştan kesmek için imleci klibin biraz sağına getirin.");
            if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
            return;
        }
        double cutDelta = (localSec - c.trimStartSec) / std::max(0.5, c.speed);
        c.trimStartSec = localSec;
        c.timelineStartSec += cutDelta;
        studioPlayheadSec_ = c.timelineStartSec;
    } else {
        if (localSec >= c.trimEndSec - 0.05 || localSec <= c.trimStartSec + 0.25) {
            SetFooterMessage(L"Sondan kesmek için imleci klibin biraz soluna getirin.");
            if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
            return;
        }
        c.trimEndSec = localSec;
        double outDur = ClipOutDur(c);
        studioPlayheadSec_ = c.timelineStartSec + std::max(0.02, outDur - 0.04);
    }
    studioSelClip_ = idx;
    studioSelOverlay_ = -1;
    studioSelMusic_ = -1;
    studioLoadedClipIdx_ = -1;
    studioLayerValid_ = false;
    studioPlayheadFastTick_ = false;
    SyncStudioMediaState(true);
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::StudioVideoHostUpdate() {
    if (studioPlayer_ && studioVideoReady_) {
        studioPlayer_->UpdateVideo();
    }
}

void MainWindow::StudioOverlayHostUpdate() {
    if (studioOverlayPlayer_ && studioOverlayReady_) {
        studioOverlayPlayer_->UpdateVideo();
    }
}

bool MainWindow::BuildStudioClipItem(const std::wstring& path, const std::wstring& name,
                                     double fallbackDurSec, StudioClipItem& outItem) const {
    outItem = {};
    outItem.path = path;
    outItem.name = name;
    outItem.sourceDurSec = fallbackDurSec;
    bool multi = false;
    double probedDur = 0.0;
    ProbeClipAudioTracks(path, multi, &probedDur);
    if (probedDur > 0.2) outItem.sourceDurSec = probedDur;
    if (outItem.sourceDurSec <= 0.2) return false;

    ClipAudioTrackLayout lay;
    if (DetectClipAudioLayout(path, lay) && lay.streamIndices.size() >= 3 &&
        lay.hasSeparateGameMic && lay.gameStreamPos >= 0 && lay.micStreamPos >= 0) {
        outItem.hasMultiTrack = true;
        outItem.mixStreamPos = lay.mixStreamPos;
        outItem.gameStreamPos = lay.gameStreamPos;
        outItem.micStreamPos = lay.micStreamPos;
    } else {
        outItem.hasMultiTrack = multi;
        outItem.mixStreamPos = lay.streamIndices.empty() ? 0 : lay.mixStreamPos;
        outItem.gameStreamPos = -1;
        outItem.micStreamPos = -1;
    }
    outItem.trimStartSec = 0.0;
    outItem.trimEndSec = outItem.sourceDurSec;
    outItem.speed = 1.0;
    outItem.gameVolPct = 100;
    outItem.micVolPct = 100;
    return true;
}

void MainWindow::OpenStudio(bool loadQueued) {
    if (!hwnd_ || studioOpen_) return;
    if (playerOpen_) CloseEmbeddedPlayer();
    activeTab_ = 1;
    if (edtSearch_) ShowWindow(edtSearch_, SW_HIDE);
    for (HWND h : settingsCtrls_) ShowWindow(h, SW_HIDE);

    studioOpen_ = true;
    studioLeftTab_ = 0;
    studioFade_ = montageFade_;
    studioVertical916_ = montageVertical916_;
    studioTargetMb_ = 0;
    studioPlayheadSec_ = 0.0;
    studioTimelineScrollSec_ = 0.0;
    studioPlaying_ = false;
    studioVideoReady_ = false;
    studioAudioReady_ = false;
    studioMicReady_ = false;
    studioOverlayReady_ = false;
    studioSeekPending_ = false;
    studioOverlaySeekPending_ = false;
    studioLoadedClipIdx_ = -1;
    studioLoadedOverlayIdx_ = -1;
    studioLoadedClipPath_.clear();
    studioLoadedMusicPath_.clear();
    studioLoadedMicPath_.clear();
    studioLoadedOverlayPath_.clear();
    studioPendingSeekSec_ = -1.0;
    studioPendingAudioSeekSec_ = -1.0;
    studioPendingMicSeekSec_ = -1.0;
    studioPendingOverlaySeekSec_ = -1.0;
    studioAppliedVol_ = -1.0f;
    studioAppliedMute_ = -1;
    studioAppliedRate_ = -1.0f;
    studioAppliedMusVol_ = -1.0f;
    studioAppliedMicVol_ = -1.0f;
    studioAppliedMicMute_ = -1;
    studioAppliedMicRate_ = -1.0f;
    studioAppliedOverlayVol_ = -1.0f;
    studioAppliedOverlayMute_ = -1;
    studioAppliedOverlayRate_ = -1.0f;
    studioLastFxActive_ = false;
    studioDragMode_ = 0;
    studioClipDragged_ = false;
    studioDragOrigStarts_.clear();
    studioGapLastTickMs_ = 0;
    studioOverlayIgnoreEndUntilMs_ = 0;
    studioHoverClipIdx_ = -1;
    studioHoverClipSide_ = 0;
    studioHoverOverlayIdx_ = -1;
    studioHoverOverlaySide_ = 0;
    studioHoverMusicIdx_ = -1;
    studioHoverMusicSide_ = 0;
    studioHoverFxIdx_ = -1;
    studioSelFx_ = -1;
    studioSelFrame_ = -1;
    studioSelOverlay_ = -1;
    studioHoverFrameIdx_ = -1;
    studioHoverFrameSide_ = 0;
    studioHoverStageCorner_ = 0;
    studioStageBodyDragged_ = false;
    studioLastVideoRc_ = {};
    studioLastOverlayVideoRc_ = {};
    studioLastFxOverlayScreenRc_ = {};

    if (loadQueued && studioClips_.empty() && !montagePaths_.empty()) {
        for (const auto& mp : montagePaths_) {
            double fallbackDur = 0.0;
            for (const auto& c : clips_) {
                if (_wcsicmp(c.filePath.c_str(), mp.c_str()) == 0) { fallbackDur = c.durationSeconds; break; }
            }
            StudioClipItem item;
            if (!BuildStudioClipItem(mp, BaseNameNoExt(mp), fallbackDur, item)) continue;
            double v1End = 0.0;
            for (const auto& sc : studioClips_) v1End = std::max(v1End, std::max(0.0, sc.timelineStartSec) + ClipOutDur(sc));
            item.timelineStartSec = v1End;
            item.speed = std::max(0.5, std::min(2.0, montageSpeed_));
            item.gameVolPct = montageGameMuted_ ? 0 : 100;
            item.micVolPct = montageMicMuted_ ? 0 : 100;
            studioClips_.push_back(std::move(item));
        }
    }
    if (!studioClips_.empty() && studioSelClip_ < 0) {
        studioSelClip_ = 0;
        studioSelMusic_ = -1;
    }

    static bool s_reg = false;
    const wchar_t* vCls = L"AnlikKlipStudioVideo";
    const wchar_t* oCls = L"AnlikKlipStudioOverlay";
    if (!s_reg) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = StudioVideoHostProc;
        wc.hInstance = hInst_;
        wc.lpszClassName = vCls;
        wc.hCursor = LoadCursorW(nullptr, IDC_HAND);
        RegisterClassExW(&wc);

        WNDCLASSEXW owc{};
        owc.cbSize = sizeof(owc);
        owc.lpfnWndProc = StudioOverlayHostProc;
        owc.hInstance = hInst_;
        owc.lpszClassName = oCls;
        RegisterClassExW(&owc);
        s_reg = true;
    }

    studioVideoHwnd_ = CreateWindowExW(0, vCls, L"", WS_CHILD | WS_CLIPSIBLINGS,
        0, 0, 160, 90, hwnd_, nullptr, hInst_, this);
    studioOverlayVideoHwnd_ = CreateWindowExW(0, oCls, L"", WS_CHILD | WS_CLIPSIBLINGS,
        0, 0, 160, 90, hwnd_, nullptr, hInst_, this);
    if (studioOverlayVideoHwnd_ && studioVideoHwnd_) {
        SetWindowPos(studioOverlayVideoHwnd_, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }

    RECT cli{};
    GetClientRect(hwnd_, &cli);
    if (!studioClips_.empty() || !studioOverlayClips_.empty()) {
        StudioFitZoomToView(cli.right, cli.bottom);
    }
    UpdateStudioLayout(cli.right, cli.bottom);
    StartStudioWaveformWorker();
    if (!studioClips_.empty() || !studioOverlayClips_.empty()) {
        SyncStudioMediaState(true);
    }
    studioLayerValid_ = false;
    studioPlayheadFastTick_ = false;
    SetTimer(hwnd_, ui::TIMER_PLAYER_ID, 33, nullptr);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::FreeStudioCache() {
    if (studioLayerDc_) {
        if (studioLayerOld_) SelectObject(studioLayerDc_, studioLayerOld_);
        if (studioLayerBmp_) DeleteObject(studioLayerBmp_);
        DeleteDC(studioLayerDc_);
    }
    studioLayerDc_ = nullptr;
    studioLayerBmp_ = nullptr;
    studioLayerOld_ = nullptr;
    studioLayerW_ = 0;
    studioLayerH_ = 0;
    studioLayerValid_ = false;
    studioPlayheadFastTick_ = false;
    studioLayerButtons_.clear();
    for (auto& kv : studioMiniThumbs_) {
        if (kv.second) DeleteObject(kv.second);
    }
    studioMiniThumbs_.clear();
}

namespace {
// Katmanda son çizilen durum (yalnızca UI thread'i). Aynıysa DIB yeniden üretilmez.
struct FxOverlayState {
    HWND hwnd = nullptr;
    int type = -1;
    double u = 0.0;
    int x = 0, y = 0, w = 0, h = 0;
};
FxOverlayState g_fxDrawn;
}

void MainWindow::DestroyStudioFxOverlay() {
    g_fxDrawn = {};
    if (studioFxOverlayHwnd_) {
        DestroyWindow(studioFxOverlayHwnd_);
        studioFxOverlayHwnd_ = nullptr;
    }
    studioLastFxOverlayScreenRc_ = {};
}

void MainWindow::CloseStudio() {
    StopStudioWaveformWorker();
    if (hwnd_) KillTimer(hwnd_, ui::TIMER_PLAYER_ID);
    ++studioGen_;

    auto releasePlayer = [](StudioMpCallback*& cb, IMFPMediaPlayer*& mp) {
        if (cb) { cb->Detach(); cb->Release(); cb = nullptr; }
        if (mp) { mp->Shutdown(); mp->Release(); mp = nullptr; }
    };
    releasePlayer(studioVideoCb_, studioPlayer_);
    releasePlayer(studioAudioCb_, studioMusicPlayer_);
    releasePlayer(studioMicCb_, studioMicPlayer_);
    releasePlayer(studioOverlayCb_, studioOverlayPlayer_);

    if (studioOverlayVideoHwnd_) {
        DestroyWindow(studioOverlayVideoHwnd_);
        studioOverlayVideoHwnd_ = nullptr;
    }
    if (studioVideoHwnd_) {
        DestroyWindow(studioVideoHwnd_);
        studioVideoHwnd_ = nullptr;
    }
    DestroyStudioFxOverlay();
    FreeStudioCache();

    studioOpen_ = false;
    studioPlaying_ = false;
    studioVideoReady_ = false;
    studioAudioReady_ = false;
    studioMicReady_ = false;
    studioOverlayReady_ = false;
    studioSeekPending_ = false;
    studioOverlaySeekPending_ = false;
    studioMicSeekPending_ = false;
    studioRatePending_ = false;
    studioMicRatePending_ = false;
    studioOverlayRatePending_ = false;
    studioRatePendingUntilMs_ = 0;
    studioMicNextSeekMs_ = 0;
    studioOverlayNextSeekMs_ = 0;
    studioLastPeriodicSyncMs_ = 0;
    studioTickLastOvIdx_ = -1;
    studioTickLastFrmIdx_ = -1;
    studioTickLastHasMus_ = false;
    studioLoadedClipIdx_ = -1;
    studioLoadedOverlayIdx_ = -1;
    studioLoadedAudioStreamPos_ = -1;
    studioLoadedClipPath_.clear();
    studioLoadedMusicPath_.clear();
    studioLoadedMicPath_.clear();
    studioLoadedOverlayPath_.clear();
    studioAppliedVol_ = -1.0f;
    studioAppliedMute_ = -1;
    studioAppliedRate_ = -1.0f;
    studioAppliedMusVol_ = -1.0f;
    studioAppliedMicVol_ = -1.0f;
    studioAppliedMicMute_ = -1;
    studioAppliedMicRate_ = -1.0f;
    studioAppliedOverlayVol_ = -1.0f;
    studioAppliedOverlayMute_ = -1;
    studioAppliedOverlayRate_ = -1.0f;
    studioLastFxActive_ = false;
    studioDragMode_ = 0;
    studioClipDragged_ = false;
    studioDragOrigStarts_.clear();
    studioGapLastTickMs_ = 0;
    studioHoverClipIdx_ = -1;
    studioHoverClipSide_ = 0;
    studioHoverOverlayIdx_ = -1;
    studioHoverOverlaySide_ = 0;
    studioHoverMusicIdx_ = -1;
    studioHoverMusicSide_ = 0;
    studioHoverFxIdx_ = -1;
    studioSelFx_ = -1;
    studioSelFrame_ = -1;
    studioSelOverlay_ = -1;
    studioHoverFrameIdx_ = -1;
    studioHoverFrameSide_ = 0;
    studioHoverStageCorner_ = 0;
    studioStageBodyDragged_ = false;
    studioLastVideoRc_ = {};
    studioLastOverlayVideoRc_ = {};
    // Free cached waveform peaks when leaving studio so idle RAM returns near baseline
    for (auto& c : studioClips_) { c.waveLoaded = false; std::vector<float>().swap(c.wavePeaks); }
    for (auto& c : studioOverlayClips_) { c.waveLoaded = false; std::vector<float>().swap(c.wavePeaks); }
    for (auto& m : studioMusic_) { m.waveLoaded = false; std::vector<float>().swap(m.wavePeaks); }

    UpdateGalleryControlVisibility();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::SyncStudioFxOverlay() {
    if (!studioOpen_ || trimBusy_ || !hwnd_ || !IsWindowVisible(hwnd_) || IsIconic(hwnd_) ||
        (studioClips_.empty() && studioOverlayClips_.empty())) {
        if (studioFxOverlayHwnd_ && IsWindowVisible(studioFxOverlayHwnd_)) {
            ShowWindow(studioFxOverlayHwnd_, SW_HIDE);
        }
        return;
    }

    const StudioTransitionItem* activeFx = nullptr;
    for (const auto& fx : studioTransitions_) {
        double halfW = std::max(0.15, fx.durationSec) * 0.5;
        if (studioPlayheadSec_ >= fx.timelineSec - halfW - 1e-4 &&
            studioPlayheadSec_ <= fx.timelineSec + halfW + 1e-4) {
            activeFx = &fx;
            break;
        }
    }
    if (!activeFx) {
        if (studioFxOverlayHwnd_ && IsWindowVisible(studioFxOverlayHwnd_)) {
            ShowWindow(studioFxOverlayHwnd_, SW_HIDE);
        }
        return;
    }

    RECT cli{};
    GetClientRect(hwnd_, &cli);
    if (cli.right <= 0 || cli.bottom <= 0) return;
    StudioGeometry gm = CalcStudioGeom(cli.right, cli.bottom, static_cast<int>(dpi_));
    RECT canvasRc = CalcStageCanvasRect(gm, studioVertical916_, static_cast<int>(dpi_));
    const int cw = static_cast<int>(canvasRc.right - canvasRc.left);
    const int ch = static_cast<int>(canvasRc.bottom - canvasRc.top);
    if (cw < 16 || ch < 16) return;

    if (!studioFxOverlayHwnd_) {
        static bool s_fxCls = false;
        const wchar_t* fxCls = L"AnlikKlipStudioFxOverlay";
        if (!s_fxCls) {
            WNDCLASSEXW fwc{};
            fwc.cbSize = sizeof(fwc);
            fwc.lpfnWndProc = DefWindowProcW;
            fwc.hInstance = hInst_;
            fwc.lpszClassName = fxCls;
            RegisterClassExW(&fwc);
            s_fxCls = true;
        }
        studioFxOverlayHwnd_ = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
            fxCls, L"", WS_POPUP,
            0, 0, cw, ch, hwnd_, nullptr, hInst_, nullptr);
    }
    if (!studioFxOverlayHwnd_) return;

    POINT scrTL{ canvasRc.left, canvasRc.top };
    ClientToScreen(hwnd_, &scrTL);

    const double dur = std::max(0.15, activeFx->durationSec);
    const double startT = activeFx->timelineSec - dur * 0.5;
    double u = std::max(0.0, std::min(1.0, (studioPlayheadSec_ - startT) / dur));
    if (!studioPlaying_ && std::abs(studioPlayheadSec_ - activeFx->timelineSec) < 0.04) u = 0.5;
    const double bell = std::sin(u * 3.14159265358979323846);

    const int fxType = static_cast<int>(activeFx->type);
    if (g_fxDrawn.hwnd == studioFxOverlayHwnd_ && g_fxDrawn.type == fxType && g_fxDrawn.u == u &&
        g_fxDrawn.x == scrTL.x && g_fxDrawn.y == scrTL.y && g_fxDrawn.w == cw && g_fxDrawn.h == ch &&
        IsWindowVisible(studioFxOverlayHwnd_)) {
        SetWindowPos(studioFxOverlayHwnd_, HWND_TOP, scrTL.x, scrTL.y, cw, ch, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        return;
    }

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = cw;
    bi.bmiHeader.biHeight = -ch;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HDC scrDc = GetDC(nullptr);
    HDC memDc = CreateCompatibleDC(scrDc);
    HBITMAP hbm = CreateDIBSection(scrDc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (hbm && memDc && bits) {
        HGDIOBJ oldBm = SelectObject(memDc, hbm);
        memset(bits, 0, static_cast<size_t>(cw) * ch * 4);
        {
            Gdiplus::Bitmap bmp(cw, ch, cw * 4, PixelFormat32bppPARGB, static_cast<BYTE*>(bits));
            Gdiplus::Graphics g(&bmp);
            g.SetSmoothingMode(Gdiplus::SmoothingModeHighSpeed);

            switch (activeFx->type) {
                case MontageTransitionType::FadeBlack: {
                    double edgeDist = std::abs(u - 0.5) * 2.0;
                    double blackStrength = 1.0 - std::pow(edgeDist, 1.35);
                    BYTE a = static_cast<BYTE>(std::max(0, std::min(250, static_cast<int>(std::lround(blackStrength * 248.0)))));
                    Gdiplus::SolidBrush br(Gdiplus::Color(a, 0, 0, 0));
                    g.FillRectangle(&br, 0, 0, cw, ch);
                    break;
                }
                case MontageTransitionType::FlashWhite: {
                    double strength = std::pow(std::max(0.0, bell), 1.85);
                    BYTE a = static_cast<BYTE>(std::max(0, std::min(245, static_cast<int>(std::lround(strength * 238.0)))));
                    Gdiplus::SolidBrush br(Gdiplus::Color(a, 255, 255, 255));
                    g.FillRectangle(&br, 0, 0, cw, ch);
                    break;
                }
                case MontageTransitionType::ZoomPunch: {
                    double strength = bell * bell;
                    BYTE ba = static_cast<BYTE>(std::max(0, std::min(210, static_cast<int>(std::lround(strength * 185.0)))));
                    BYTE fa = static_cast<BYTE>(std::max(0, std::min(150, static_cast<int>(std::lround(std::pow(strength, 1.5) * 120.0)))));
                    Gdiplus::SolidBrush brF(Gdiplus::Color(fa, 224, 242, 254));
                    g.FillRectangle(&brF, 0, 0, cw, ch);
                    float pad = static_cast<float>((1.0 - strength * 0.25) * 24.0);
                    Gdiplus::Pen pZoom(Gdiplus::Color(ba, 96, 165, 250), 4.0f);
                    g.DrawRectangle(&pZoom, pad, pad, static_cast<float>(cw) - pad * 2.0f, static_cast<float>(ch) - pad * 2.0f);
                    break;
                }
                case MontageTransitionType::GlitchShake: {
                    double amp = std::max(0.25, bell * bell);
                    uint32_t seed = static_cast<uint32_t>(std::llround(u * 120.0)) * 2654435761u + 37u;
                    int bands = 9;
                    int bandH = std::max(8, ch / bands);
                    for (int b = 0; b < bands; ++b) {
                        uint32_t hsh = (seed ^ (static_cast<uint32_t>(b) * 2246822519u)) * 3266489917u;
                        if ((hsh % 10u) < 6u) {
                            BYTE a = static_cast<BYTE>(std::min(205, static_cast<int>(135.0 * amp)));
                            Gdiplus::Color c = ((b & 1) == 0)
                                ? Gdiplus::Color(a, 34, 211, 238)
                                : Gdiplus::Color(a, 236, 72, 153);
                            if ((hsh % 11u) == 0u) c = Gdiplus::Color(a, 255, 255, 255);
                            Gdiplus::SolidBrush brG(c);
                            int xShift = static_cast<int>((hsh >> 8) % 60u) - 30;
                            int bh = std::max(4, bandH / 3);
                            g.FillRectangle(&brG, xShift, b * bandH + (bandH / 3), cw, bh);
                        }
                    }
                    break;
                }
                case MontageTransitionType::SlideWipe: {
                    int covL = 0, covR = 0, edgePos = 0;
                    if (u < 0.5) {
                        covR = static_cast<int>(std::lround(cw * (u * 2.0)));
                        edgePos = covR;
                    } else {
                        covL = static_cast<int>(std::lround(cw * ((u - 0.5) * 2.0)));
                        covR = cw;
                        edgePos = covL;
                    }
                    if (covR > covL) {
                        Gdiplus::SolidBrush brBk(Gdiplus::Color(246, 0, 0, 0));
                        g.FillRectangle(&brBk, covL, 0, covR - covL, ch);
                    }
                    Gdiplus::SolidBrush brBar(Gdiplus::Color(235, 255, 255, 255));
                    g.FillRectangle(&brBar, std::max(0, edgePos - 4), 0, 8, ch);
                    break;
                }
            }
        }
        POINT srcPt{ 0, 0 };
        SIZE dstSz{ cw, ch };
        BLENDFUNCTION bf{};
        bf.BlendOp = AC_SRC_OVER;
        bf.SourceConstantAlpha = 255;
        bf.AlphaFormat = AC_SRC_ALPHA;
        SetWindowPos(studioFxOverlayHwnd_, HWND_TOP, scrTL.x, scrTL.y, cw, ch, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        if (UpdateLayeredWindow(studioFxOverlayHwnd_, scrDc, &scrTL, &dstSz, memDc, &srcPt, 0, &bf, ULW_ALPHA)) {
            g_fxDrawn = { studioFxOverlayHwnd_, fxType, u, static_cast<int>(scrTL.x), static_cast<int>(scrTL.y), cw, ch };
        } else {
            g_fxDrawn = {};
        }
        SelectObject(memDc, oldBm);
    }
    if (hbm) DeleteObject(hbm);
    if (memDc) DeleteDC(memDc);
    if (scrDc) ReleaseDC(nullptr, scrDc);
}

void MainWindow::UpdateStudioLayout(int cw, int ch) {
    if (!studioOpen_ || !studioVideoHwnd_ || cw <= 0 || ch <= 0) return;
    studioLayerValid_ = false;
    studioPlayheadFastTick_ = false;
    if ((studioClips_.empty() && studioOverlayClips_.empty()) || trimBusy_) {
        ShowWindow(studioVideoHwnd_, SW_HIDE);
        if (studioOverlayVideoHwnd_) ShowWindow(studioOverlayVideoHwnd_, SW_HIDE);
        studioLastVideoRc_ = {};
        studioLastOverlayVideoRc_ = {};
        SyncStudioFxOverlay();
        return;
    }
    StudioGeometry gm = CalcStudioGeom(cw, ch, static_cast<int>(dpi_));
    RECT canvasRc = CalcStageCanvasRect(gm, studioVertical916_, static_cast<int>(dpi_));
    MontageFrameSpec f = ResolveFrameAt(studioFrames_, studioPlayheadSec_);
    RECT vRc = CalcVideoSubRect(canvasRc, f);

    int tmpIdx = -1;
    double tmpLocal = 0.0, tmpStart = 0.0;
    const bool inClip = MapTimelineToClip(studioPlayheadSec_, tmpIdx, tmpLocal, tmpStart);
    ShowWindow(studioVideoHwnd_, inClip ? SW_SHOW : SW_HIDE);
    SetWindowPos(studioVideoHwnd_, nullptr, vRc.left, vRc.top,
        std::max<int>(8, vRc.right - vRc.left), std::max<int>(8, vRc.bottom - vRc.top),
        SWP_NOZORDER | SWP_NOACTIVATE);
    studioLastVideoRc_ = vRc;
    if (inClip && studioPlayer_) studioPlayer_->UpdateVideo();

    if (studioOverlayVideoHwnd_) {
        int ovIdx = -1;
        double ovLoc = 0.0, ovStart = 0.0;
        const bool inOv = MapTimelineToOverlayClip(studioPlayheadSec_, ovIdx, ovLoc, ovStart) && ovIdx >= 0;
        if (inOv) {
            const auto& ov = studioOverlayClips_[static_cast<size_t>(ovIdx)];
            MontageFrameSpec ovF{};
            ovF.centerX = ov.pipCenterX;
            ovF.centerY = ov.pipCenterY;
            ovF.scale = ov.pipScale;
            RECT oRc = CalcVideoSubRect(canvasRc, ovF);
            ShowWindow(studioOverlayVideoHwnd_, SW_SHOW);
            SetWindowPos(studioOverlayVideoHwnd_, HWND_TOP, oRc.left, oRc.top,
                std::max<int>(8, oRc.right - oRc.left), std::max<int>(8, oRc.bottom - oRc.top),
                SWP_NOACTIVATE);
            studioLastOverlayVideoRc_ = oRc;
            if (studioOverlayPlayer_) studioOverlayPlayer_->UpdateVideo();
        } else {
            ShowWindow(studioOverlayVideoHwnd_, SW_HIDE);
            studioLastOverlayVideoRc_ = {};
        }
    }
    SyncStudioFxOverlay();
}

void MainWindow::SyncStudioVideoFrameRect() {
    if (!studioOpen_ || !studioVideoHwnd_ || !hwnd_ || (studioClips_.empty() && studioOverlayClips_.empty()) || trimBusy_) return;
    RECT cli{};
    GetClientRect(hwnd_, &cli);
    if (cli.right <= 0 || cli.bottom <= 0) return;
    StudioGeometry gm = CalcStudioGeom(cli.right, cli.bottom, static_cast<int>(dpi_));
    RECT canvasRc = CalcStageCanvasRect(gm, studioVertical916_, static_cast<int>(dpi_));
    MontageFrameSpec f = ResolveFrameAt(studioFrames_, studioPlayheadSec_);
    RECT vRc = CalcVideoSubRect(canvasRc, f);

    // Subtle real-time glitch/zoom punch preview shift on active FX
    int dxShake = 0;
    for (const auto& fx : studioTransitions_) {
        double dur = std::max(0.15, fx.durationSec);
        double halfW = dur * 0.5;
        if (studioPlayheadSec_ >= fx.timelineSec - halfW && studioPlayheadSec_ <= fx.timelineSec + halfW) {
            if (fx.type == MontageTransitionType::GlitchShake) {
                double u = (studioPlayheadSec_ - (fx.timelineSec - halfW)) / dur;
                dxShake = ((static_cast<int>(std::llround(u * 40.0)) & 1) ? 1 : -1) * S(5);
            }
            break;
        }
    }
    OffsetRect(&vRc, dxShake, 0);

    if (vRc.left != studioLastVideoRc_.left || vRc.top != studioLastVideoRc_.top ||
        vRc.right != studioLastVideoRc_.right || vRc.bottom != studioLastVideoRc_.bottom) {
        SetWindowPos(studioVideoHwnd_, nullptr, vRc.left, vRc.top,
            std::max<int>(8, vRc.right - vRc.left), std::max<int>(8, vRc.bottom - vRc.top),
            SWP_NOZORDER | SWP_NOACTIVATE);
        studioLastVideoRc_ = vRc;
        if (studioPlayer_) studioPlayer_->UpdateVideo();
        InvalidateRect(hwnd_, &gm.stageRc, FALSE);
    }

    if (studioOverlayVideoHwnd_) {
        int ovIdx = -1;
        double ovLoc = 0.0, ovStart = 0.0;
        if (MapTimelineToOverlayClip(studioPlayheadSec_, ovIdx, ovLoc, ovStart) && ovIdx >= 0) {
            const auto& ov = studioOverlayClips_[static_cast<size_t>(ovIdx)];
            MontageFrameSpec ovF{};
            ovF.centerX = ov.pipCenterX;
            ovF.centerY = ov.pipCenterY;
            ovF.scale = ov.pipScale;
            RECT oRc = CalcVideoSubRect(canvasRc, ovF);
            OffsetRect(&oRc, dxShake, 0);
            if (!IsWindowVisible(studioOverlayVideoHwnd_) ||
                oRc.left != studioLastOverlayVideoRc_.left || oRc.top != studioLastOverlayVideoRc_.top ||
                oRc.right != studioLastOverlayVideoRc_.right || oRc.bottom != studioLastOverlayVideoRc_.bottom) {
                if (!IsWindowVisible(studioOverlayVideoHwnd_)) ShowWindow(studioOverlayVideoHwnd_, SW_SHOW);
                SetWindowPos(studioOverlayVideoHwnd_, HWND_TOP, oRc.left, oRc.top,
                    std::max<int>(8, oRc.right - oRc.left), std::max<int>(8, oRc.bottom - oRc.top),
                    SWP_NOACTIVATE);
                studioLastOverlayVideoRc_ = oRc;
                if (studioOverlayPlayer_) studioOverlayPlayer_->UpdateVideo();
                InvalidateRect(hwnd_, &gm.stageRc, FALSE);
            }
        } else if (IsWindowVisible(studioOverlayVideoHwnd_)) {
            ShowWindow(studioOverlayVideoHwnd_, SW_HIDE);
            studioLastOverlayVideoRc_ = {};
            InvalidateRect(hwnd_, &gm.stageRc, FALSE);
        }
    }
}

void MainWindow::StopStudioWaveformWorker() {
    studioWaveStop_.store(true);
    if (studioWaveThread_.joinable()) {
        studioWaveThread_.join();
    }
    studioWaveStop_.store(false);
}

void MainWindow::StartStudioWaveformWorker() {
    StopStudioWaveformWorker();
    struct Task { bool isMusic; std::wstring path; };
    std::vector<Task> jobs;
    auto pushUnique = [&](bool isMus, const std::wstring& p) {
        for (const auto& j : jobs) {
            if (j.isMusic == isMus && _wcsicmp(j.path.c_str(), p.c_str()) == 0) return;
        }
        jobs.push_back({ isMus, p });
    };
    for (const auto& c : studioClips_) {
        if (!c.waveLoaded && !c.path.empty()) pushUnique(false, c.path);
    }
    for (const auto& c : studioOverlayClips_) {
        if (!c.waveLoaded && !c.path.empty()) pushUnique(false, c.path);
    }
    for (const auto& m : studioMusic_) {
        if (!m.waveLoaded && !m.path.empty()) pushUnique(true, m.path);
    }
    if (jobs.empty() || !hwnd_) return;

    const uint64_t gen = studioGen_.load();
    HWND target = hwnd_;
    studioWaveThread_ = std::thread([this, target, gen, jobs = std::move(jobs)]() {
        ComScope com(COINIT_MULTITHREADED);
        for (const auto& job : jobs) {
            if (studioWaveStop_.load() || studioGen_.load() != gen) break;
            std::vector<float> peaks;
            if (ExtractAudioWaveform(job.path, 0, 140, peaks, &studioWaveStop_) && !peaks.empty()) {
                auto* msg = new StudioWaveDoneMsg{ gen, job.isMusic, job.path, std::move(peaks) };
                if (!PostMessageW(target, ui::WM_MW_STUDIO_WAVE_READY, 0, reinterpret_cast<LPARAM>(msg))) {
                    delete msg;
                }
            }
        }
    });
}

void MainWindow::SyncStudioMediaState(bool forceSeekVideo) {
    if (!studioOpen_ || trimBusy_ || !studioVideoHwnd_) return;
    if (studioClips_.empty() && studioOverlayClips_.empty()) {
        auto pauseIfPlaying = [](IMFPMediaPlayer* p) {
            if (!p) return;
            MFP_MEDIAPLAYER_STATE st = MFP_MEDIAPLAYER_STATE_EMPTY;
            if (FAILED(p->GetState(&st)) || st == MFP_MEDIAPLAYER_STATE_PLAYING) p->Pause();
        };
        pauseIfPlaying(studioPlayer_);
        pauseIfPlaying(studioMicPlayer_);
        pauseIfPlaying(studioOverlayPlayer_);
        pauseIfPlaying(studioMusicPlayer_);
        studioPlaying_ = false;
        if (IsWindowVisible(studioVideoHwnd_)) ShowWindow(studioVideoHwnd_, SW_HIDE);
        if (studioOverlayVideoHwnd_ && IsWindowVisible(studioOverlayVideoHwnd_)) ShowWindow(studioOverlayVideoHwnd_, SW_HIDE);
        SyncStudioFxOverlay();
        return;
    }

    int segIdx = -1;
    double localSec = 0.0, clipStartOut = 0.0;
    const bool hasV1Clip = MapTimelineToClip(studioPlayheadSec_, segIdx, localSec, clipStartOut) && segIdx >= 0;
    bool v1SplitMic = false;
    float v1MicVol = 0.0f;
    bool v1MicMute = true;
    double v1Speed = 1.0;

    if (!hasV1Clip) {
        if (studioPlayer_) {
            MFP_MEDIAPLAYER_STATE st = MFP_MEDIAPLAYER_STATE_EMPTY;
            if (FAILED(studioPlayer_->GetState(&st)) || st == MFP_MEDIAPLAYER_STATE_PLAYING) {
                studioPlayer_->Pause();
            }
        }
        if (studioMicPlayer_) {
            MFP_MEDIAPLAYER_STATE mst = MFP_MEDIAPLAYER_STATE_EMPTY;
            if (FAILED(studioMicPlayer_->GetState(&mst)) || mst == MFP_MEDIAPLAYER_STATE_PLAYING) {
                studioMicPlayer_->Pause();
            }
        }
        studioLoadedClipIdx_ = -1;
        if (IsWindowVisible(studioVideoHwnd_)) {
            ShowWindow(studioVideoHwnd_, SW_HIDE);
            if (hwnd_) {
                RECT cli{};
                GetClientRect(hwnd_, &cli);
                StudioGeometry gm = CalcStudioGeom(cli.right, cli.bottom, static_cast<int>(dpi_));
                InvalidateRect(hwnd_, &gm.stageRc, FALSE);
            }
        }
    } else {
        const auto& clip = studioClips_[static_cast<size_t>(segIdx)];
        v1Speed = clip.speed;
        float previewVol = 1.0f;
        bool previewMute = false;
        ComputeClipPreviewAudio(clip, previewVol, previewMute, v1MicVol, v1MicMute, v1SplitMic);

        SyncStudioVideoFrameRect();
        if (!IsWindowVisible(studioVideoHwnd_)) ShowWindow(studioVideoHwnd_, SW_SHOW);

        if (!studioPlayer_) {
            studioVideoCb_ = new StudioMpCallback(hwnd_, studioGen_.load(), 0);
            HRESULT hr = MFPCreateMediaPlayer(nullptr, FALSE, MFP_OPTION_NONE,
                studioVideoCb_, studioVideoHwnd_, &studioPlayer_);
            if (FAILED(hr) || !studioPlayer_) return;
        }

        const int wantAudioPos = v1SplitMic ? clip.gameStreamPos : clip.mixStreamPos;
        const bool needNewItem = (_wcsicmp(studioLoadedClipPath_.c_str(), clip.path.c_str()) != 0) ||
                                 (studioLoadedAudioStreamPos_ != wantAudioPos);
        if (needNewItem) {
            studioVideoReady_ = false;
            studioSeekPending_ = true;
            studioRatePending_ = false;
            studioIgnoreEndUntilMs_ = GetTickCount64() + 700;
            studioLoadedClipIdx_ = segIdx;
            studioLoadedAudioStreamPos_ = wantAudioPos;
            studioLoadedClipPath_ = clip.path;
            studioPendingSeekSec_ = localSec;
            studioAppliedVol_ = -1.0f;
            studioAppliedMute_ = -1;
            studioAppliedRate_ = -1.0f;
            IMFPMediaItem* item = nullptr;
            if (SUCCEEDED(studioPlayer_->CreateMediaItemFromURL(clip.path.c_str(), TRUE, 0, &item)) && item) {
                SelectPreviewStreams(item, wantAudioPos, true);
                studioPlayer_->SetMediaItem(item);
                item->Release();
            } else {
                studioSeekPending_ = false;
            }
        } else if (studioVideoReady_) {
            studioLoadedClipIdx_ = segIdx;
            const int wantMute = previewMute ? 1 : 0;
            const float wantRate = static_cast<float>(clip.speed);
            if (std::abs(previewVol - studioAppliedVol_) > 0.002f) {
                studioPlayer_->SetVolume(previewVol);
                studioAppliedVol_ = previewVol;
            }
            if (wantMute != studioAppliedMute_) {
                studioPlayer_->SetMute(wantMute ? TRUE : FALSE);
                studioAppliedMute_ = wantMute;
            }
            const bool prevPendingR = studioRatePending_;
            ApplyPlayerRateSafe(studioPlayer_, wantRate, studioAppliedRate_, &studioRatePending_);
            if (studioRatePending_ && !prevPendingR) {
                studioRatePendingUntilMs_ = GetTickCount64() + 260;
            }
            MFP_MEDIAPLAYER_STATE vState = MFP_MEDIAPLAYER_STATE_EMPTY;
            const bool haveVState = SUCCEEDED(studioPlayer_->GetState(&vState));
            if (forceSeekVideo) {
                PROPVARIANT pos;
                PropVariantInit(&pos);
                pos.vt = VT_I8;
                pos.hVal.QuadPart = static_cast<LONGLONG>(localSec * 1e7);
                studioSeekPending_ = true;
                studioIgnoreEndUntilMs_ = GetTickCount64() + 550;
                if (FAILED(studioPlayer_->SetPosition(MFP_POSITIONTYPE_100NS, &pos))) {
                    studioSeekPending_ = false;
                }
                PropVariantClear(&pos);
            }
            if (studioPlaying_) {
                if (!studioRatePending_) {
                    const bool needPlay = !haveVState || (vState != MFP_MEDIAPLAYER_STATE_PLAYING);
                    if (forceSeekVideo || needPlay) studioPlayer_->UpdateVideo();
                    if (needPlay) studioPlayer_->Play();
                }
            } else {
                const bool needPause = !haveVState || (vState == MFP_MEDIAPLAYER_STATE_PLAYING);
                if (forceSeekVideo || needPause) studioPlayer_->UpdateVideo();
                if (needPause) studioPlayer_->Pause();
            }
        }
    }

    // Sync independent Microphone audio player for V1 multi-track clips (role = 2)
    if (hasV1Clip && v1SplitMic && studioPlaying_ && !v1MicMute) {
        const auto& clip = studioClips_[static_cast<size_t>(segIdx)];
        if (!studioMicPlayer_) {
            studioMicCb_ = new StudioMpCallback(hwnd_, studioGen_.load(), 2);
            MFPCreateMediaPlayer(nullptr, FALSE, MFP_OPTION_NONE, studioMicCb_, nullptr, &studioMicPlayer_);
        }
        if (studioMicPlayer_) {
            if (_wcsicmp(studioLoadedMicPath_.c_str(), clip.path.c_str()) != 0) {
                studioMicReady_ = false;
                studioMicSeekPending_ = false;
                studioMicRatePending_ = false;
                studioLoadedMicPath_ = clip.path;
                studioPendingMicSeekSec_ = localSec;
                studioAppliedMicVol_ = -1.0f;
                studioAppliedMicMute_ = -1;
                studioAppliedMicRate_ = -1.0f;
                IMFPMediaItem* mItem = nullptr;
                if (SUCCEEDED(studioMicPlayer_->CreateMediaItemFromURL(clip.path.c_str(), TRUE, 0, &mItem)) && mItem) {
                    SelectPreviewStreams(mItem, clip.micStreamPos, false);
                    studioMicPlayer_->SetMediaItem(mItem);
                    mItem->Release();
                }
            } else if (studioMicReady_) {
                if (std::abs(v1MicVol - studioAppliedMicVol_) > 0.002f) {
                    studioMicPlayer_->SetVolume(v1MicVol);
                    studioAppliedMicVol_ = v1MicVol;
                }
                if (studioAppliedMicMute_ != 0) {
                    studioMicPlayer_->SetMute(FALSE);
                    studioAppliedMicMute_ = 0;
                }
                ApplyPlayerRateSafe(studioMicPlayer_, static_cast<float>(v1Speed), studioAppliedMicRate_, &studioMicRatePending_);
                PROPVARIANT mPos;
                PropVariantInit(&mPos);
                double curMSec = localSec;
                if (SUCCEEDED(studioMicPlayer_->GetPosition(MFP_POSITIONTYPE_100NS, &mPos)) && mPos.vt == VT_I8) {
                    curMSec = static_cast<double>(mPos.hVal.QuadPart) / 1e7;
                }
                PropVariantClear(&mPos);
                ULONGLONG nowMs = GetTickCount64();
                if (forceSeekVideo || (!studioMicSeekPending_ && nowMs >= studioMicNextSeekMs_ && std::abs(curMSec - localSec) > 0.45)) {
                    PROPVARIANT np;
                    PropVariantInit(&np);
                    np.vt = VT_I8;
                    np.hVal.QuadPart = static_cast<LONGLONG>(localSec * 1e7);
                    studioMicSeekPending_ = SUCCEEDED(studioMicPlayer_->SetPosition(MFP_POSITIONTYPE_100NS, &np));
                    studioMicNextSeekMs_ = nowMs + 700;
                    PropVariantClear(&np);
                }
                MFP_MEDIAPLAYER_STATE mState = MFP_MEDIAPLAYER_STATE_EMPTY;
                if (!studioMicRatePending_ && (FAILED(studioMicPlayer_->GetState(&mState)) || mState != MFP_MEDIAPLAYER_STATE_PLAYING)) {
                    studioMicPlayer_->Play();
                }
            }
        }
    } else if (studioMicPlayer_ && studioMicReady_) {
        MFP_MEDIAPLAYER_STATE mState = MFP_MEDIAPLAYER_STATE_EMPTY;
        if (FAILED(studioMicPlayer_->GetState(&mState)) || mState == MFP_MEDIAPLAYER_STATE_PLAYING) {
            studioMicPlayer_->Pause();
        }
    }

    // Sync V2 PiP Overlay Video Player (role = 3)
    if (studioOverlayVideoHwnd_) {
        int ovIdx = -1;
        double ovLocalSec = 0.0, ovStartOut = 0.0;
        const bool hasV2 = MapTimelineToOverlayClip(studioPlayheadSec_, ovIdx, ovLocalSec, ovStartOut) && ovIdx >= 0;
        if (!hasV2) {
            if (studioOverlayPlayer_) {
                MFP_MEDIAPLAYER_STATE ost = MFP_MEDIAPLAYER_STATE_EMPTY;
                if (FAILED(studioOverlayPlayer_->GetState(&ost)) || ost == MFP_MEDIAPLAYER_STATE_PLAYING) {
                    studioOverlayPlayer_->Pause();
                }
            }
            studioLoadedOverlayIdx_ = -1;
            if (IsWindowVisible(studioOverlayVideoHwnd_)) {
                ShowWindow(studioOverlayVideoHwnd_, SW_HIDE);
                studioLastOverlayVideoRc_ = {};
                if (hwnd_) {
                    RECT cli{};
                    GetClientRect(hwnd_, &cli);
                    StudioGeometry gm = CalcStudioGeom(cli.right, cli.bottom, static_cast<int>(dpi_));
                    InvalidateRect(hwnd_, &gm.stageRc, FALSE);
                }
            }
        } else {
            const auto& ov = studioOverlayClips_[static_cast<size_t>(ovIdx)];
            SyncStudioVideoFrameRect();
            if (!studioOverlayPlayer_) {
                studioOverlayCb_ = new StudioMpCallback(hwnd_, studioGen_.load(), 3);
                MFPCreateMediaPlayer(nullptr, FALSE, MFP_OPTION_NONE,
                    studioOverlayCb_, studioOverlayVideoHwnd_, &studioOverlayPlayer_);
            }
            if (studioOverlayPlayer_) {
                const bool needNewOv = (_wcsicmp(studioLoadedOverlayPath_.c_str(), ov.path.c_str()) != 0);
                int selAudioPos = ov.mixStreamPos;
                float ovVol = std::max(0.0f, std::min(1.0f,
                    static_cast<float>(ov.hasMultiTrack ? std::max(ov.gameVolPct, ov.micVolPct) : ov.gameVolPct) / 100.0f));
                bool ovMute = (ov.gameVolPct <= 0 && (!ov.hasMultiTrack || ov.micVolPct <= 0));
                if (ov.hasMultiTrack && ov.gameStreamPos >= 0 && ov.micStreamPos >= 0) {
                    if (ov.gameVolPct > 0 && ov.micVolPct <= 0) {
                        selAudioPos = ov.gameStreamPos;
                        ovVol = std::max(0.0f, std::min(1.0f, static_cast<float>(ov.gameVolPct) / 100.0f));
                    } else if (ov.micVolPct > 0 && ov.gameVolPct <= 0) {
                        selAudioPos = ov.micStreamPos;
                        ovVol = std::max(0.0f, std::min(1.0f, static_cast<float>(ov.micVolPct) / 100.0f));
                    }
                }
                if (needNewOv) {
                    studioOverlayReady_ = false;
                    studioOverlaySeekPending_ = true;
                    studioOverlayRatePending_ = false;
                    studioOverlayIgnoreEndUntilMs_ = GetTickCount64() + 700;
                    studioLoadedOverlayIdx_ = ovIdx;
                    studioLoadedOverlayPath_ = ov.path;
                    studioPendingOverlaySeekSec_ = ovLocalSec;
                    studioAppliedOverlayVol_ = -1.0f;
                    studioAppliedOverlayMute_ = -1;
                    studioAppliedOverlayRate_ = -1.0f;
                    IMFPMediaItem* oItem = nullptr;
                    if (SUCCEEDED(studioOverlayPlayer_->CreateMediaItemFromURL(ov.path.c_str(), TRUE, 0, &oItem)) && oItem) {
                        SelectPreviewStreams(oItem, selAudioPos, true);
                        studioOverlayPlayer_->SetMediaItem(oItem);
                        oItem->Release();
                    } else {
                        studioOverlaySeekPending_ = false;
                    }
                } else if (studioOverlayReady_) {
                    studioLoadedOverlayIdx_ = ovIdx;
                    const int wantMute = ovMute ? 1 : 0;
                    if (std::abs(ovVol - studioAppliedOverlayVol_) > 0.002f) {
                        studioOverlayPlayer_->SetVolume(ovVol);
                        studioAppliedOverlayVol_ = ovVol;
                    }
                    if (wantMute != studioAppliedOverlayMute_) {
                        studioOverlayPlayer_->SetMute(wantMute ? TRUE : FALSE);
                        studioAppliedOverlayMute_ = wantMute;
                    }
                    ApplyPlayerRateSafe(studioOverlayPlayer_, static_cast<float>(ov.speed), studioAppliedOverlayRate_, &studioOverlayRatePending_);
                    double curOvSec = ovLocalSec;
                    PROPVARIANT oPos;
                    PropVariantInit(&oPos);
                    if (SUCCEEDED(studioOverlayPlayer_->GetPosition(MFP_POSITIONTYPE_100NS, &oPos)) && oPos.vt == VT_I8) {
                        curOvSec = static_cast<double>(oPos.hVal.QuadPart) / 1e7;
                    }
                    PropVariantClear(&oPos);
                    ULONGLONG nowMs = GetTickCount64();
                    if (forceSeekVideo || (!studioOverlaySeekPending_ && nowMs >= studioOverlayNextSeekMs_ && hasV1Clip && std::abs(curOvSec - ovLocalSec) > 0.45)) {
                        PROPVARIANT np;
                        PropVariantInit(&np);
                        np.vt = VT_I8;
                        np.hVal.QuadPart = static_cast<LONGLONG>(ovLocalSec * 1e7);
                        studioOverlaySeekPending_ = true;
                        studioOverlayNextSeekMs_ = nowMs + 700;
                        studioOverlayIgnoreEndUntilMs_ = nowMs + 450;
                        if (FAILED(studioOverlayPlayer_->SetPosition(MFP_POSITIONTYPE_100NS, &np))) {
                            studioOverlaySeekPending_ = false;
                        }
                        PropVariantClear(&np);
                    }
                    MFP_MEDIAPLAYER_STATE oState = MFP_MEDIAPLAYER_STATE_EMPTY;
                    const bool haveOState = SUCCEEDED(studioOverlayPlayer_->GetState(&oState));
                    if (studioPlaying_) {
                        if (!studioOverlayRatePending_) {
                            const bool needPlay = !haveOState || (oState != MFP_MEDIAPLAYER_STATE_PLAYING);
                            if (forceSeekVideo || needPlay) studioOverlayPlayer_->UpdateVideo();
                            if (needPlay) studioOverlayPlayer_->Play();
                        }
                    } else {
                        const bool needPause = !haveOState || (oState == MFP_MEDIAPLAYER_STATE_PLAYING);
                        if (forceSeekVideo || needPause) studioOverlayPlayer_->UpdateVideo();
                        if (needPause) studioOverlayPlayer_->Pause();
                    }
                }
            }
        }
    }

    // Sync secondary audio-only MP3 preview player (created only when music exists, role = 1)
    const StudioMusicItem* activeMus = nullptr;
    for (const auto& m : studioMusic_) {
        if (studioPlayheadSec_ >= m.timelineStartSec && studioPlayheadSec_ < m.timelineStartSec + m.durationSec - 0.04) {
            activeMus = &m;
            break;
        }
    }
    if (studioPlaying_ && activeMus && activeMus->volPct > 0) {
        if (!studioMusicPlayer_) {
            studioAudioCb_ = new StudioMpCallback(hwnd_, studioGen_.load(), 1);
            MFPCreateMediaPlayer(nullptr, FALSE, MFP_OPTION_NONE, studioAudioCb_, nullptr, &studioMusicPlayer_);
        }
        if (studioMusicPlayer_) {
            double targetASec = activeMus->trimStartSec + (studioPlayheadSec_ - activeMus->timelineStartSec);
            float musVol = std::max(0.0f, std::min(1.0f, static_cast<float>(activeMus->volPct) / 100.0f));
            if (_wcsicmp(studioLoadedMusicPath_.c_str(), activeMus->path.c_str()) != 0) {
                studioAudioReady_ = false;
                studioLoadedMusicPath_ = activeMus->path;
                studioPendingAudioSeekSec_ = targetASec;
                studioAppliedMusVol_ = -1.0f;
                IMFPMediaItem* aItem = nullptr;
                if (SUCCEEDED(studioMusicPlayer_->CreateMediaItemFromURL(activeMus->path.c_str(), TRUE, 0, &aItem)) && aItem) {
                    studioMusicPlayer_->SetMediaItem(aItem);
                    aItem->Release();
                }
            } else if (studioAudioReady_) {
                if (std::abs(musVol - studioAppliedMusVol_) > 0.002f) {
                    studioMusicPlayer_->SetVolume(musVol);
                    studioAppliedMusVol_ = musVol;
                }
                PROPVARIANT aPos;
                PropVariantInit(&aPos);
                double curASec = targetASec;
                if (SUCCEEDED(studioMusicPlayer_->GetPosition(MFP_POSITIONTYPE_100NS, &aPos)) && aPos.vt == VT_I8) {
                    curASec = static_cast<double>(aPos.hVal.QuadPart) / 1e7;
                }
                PropVariantClear(&aPos);
                if (forceSeekVideo || std::abs(curASec - targetASec) > 0.40) {
                    PROPVARIANT np;
                    PropVariantInit(&np);
                    np.vt = VT_I8;
                    np.hVal.QuadPart = static_cast<LONGLONG>(targetASec * 1e7);
                    studioMusicPlayer_->SetPosition(MFP_POSITIONTYPE_100NS, &np);
                    PropVariantClear(&np);
                }
                MFP_MEDIAPLAYER_STATE aState = MFP_MEDIAPLAYER_STATE_EMPTY;
                if (FAILED(studioMusicPlayer_->GetState(&aState)) || aState != MFP_MEDIAPLAYER_STATE_PLAYING) {
                    studioMusicPlayer_->Play();
                }
            }
        }
    } else if (studioMusicPlayer_ && studioAudioReady_) {
        MFP_MEDIAPLAYER_STATE aState = MFP_MEDIAPLAYER_STATE_EMPTY;
        if (FAILED(studioMusicPlayer_->GetState(&aState)) || aState == MFP_MEDIAPLAYER_STATE_PLAYING) {
            studioMusicPlayer_->Pause();
        }
    }
    SyncStudioFxOverlay();
}

void MainWindow::UpdateStudioMetrics() {
    if (!studioOpen_) return;
    if (!studioPlaying_) {
        // Duraklatılmışken zamanlayıcı boşuna uyanmasın; StudioTogglePlayPause yeniden kurar.
        if (hwnd_) KillTimer(hwnd_, ui::TIMER_PLAYER_ID);
        return;
    }
    if (trimBusy_) return;
    if (studioClips_.empty() && studioOverlayClips_.empty()) {
        studioPlaying_ = false;
        studioGapLastTickMs_ = 0;
        SyncStudioFxOverlay();
        return;
    }

    int curIdx = -1;
    double tmpL = 0.0, tmpC = 0.0;
    if (!MapTimelineToClip(studioPlayheadSec_, curIdx, tmpL, tmpC) || curIdx < 0) {
        if (studioPlayer_) {
            MFP_MEDIAPLAYER_STATE vState = MFP_MEDIAPLAYER_STATE_EMPTY;
            if (FAILED(studioPlayer_->GetState(&vState)) || vState == MFP_MEDIAPLAYER_STATE_PLAYING) {
                studioPlayer_->Pause();
            }
        }
        if (studioMicPlayer_) {
            MFP_MEDIAPLAYER_STATE mState = MFP_MEDIAPLAYER_STATE_EMPTY;
            if (FAILED(studioMicPlayer_->GetState(&mState)) || mState == MFP_MEDIAPLAYER_STATE_PLAYING) {
                studioMicPlayer_->Pause();
            }
        }
        bool hidVideoWindow = false;
        if (studioVideoHwnd_ && IsWindowVisible(studioVideoHwnd_)) {
            ShowWindow(studioVideoHwnd_, SW_HIDE);
            hidVideoWindow = true;
        }
        ULONGLONG now = GetTickCount64();
        if (studioGapLastTickMs_ == 0) {
            studioGapLastTickMs_ = now;
        } else {
            double dt = std::min(0.15, static_cast<double>(now - studioGapLastTickMs_) / 1000.0);
            studioGapLastTickMs_ = now;
            studioPlayheadSec_ += dt;
        }
        const double tot = StudioTotalDuration();
        if (studioPlayheadSec_ >= tot - 1e-4) {
            studioPlayheadSec_ = tot;
            studioPlaying_ = false;
            studioGapLastTickMs_ = 0;
            if (studioOverlayPlayer_) studioOverlayPlayer_->Pause();
            if (studioMusicPlayer_) {
                MFP_MEDIAPLAYER_STATE aState = MFP_MEDIAPLAYER_STATE_EMPTY;
                if (FAILED(studioMusicPlayer_->GetState(&aState)) || aState == MFP_MEDIAPLAYER_STATE_PLAYING) {
                    studioMusicPlayer_->Pause();
                }
            }
            SyncStudioFxOverlay();
        } else {
            int nextIdx = -1;
            double nl = 0.0, nc = 0.0;
            if (MapTimelineToClip(studioPlayheadSec_, nextIdx, nl, nc) && nextIdx >= 0) {
                studioGapLastTickMs_ = 0;
                studioPlayheadSec_ = std::max(0.0, studioClips_[static_cast<size_t>(nextIdx)].timelineStartSec) + 0.001;
                SyncStudioMediaState(true);
            } else {
                SyncStudioVideoFrameRect();
                SyncStudioMediaState(false);
            }
        }
        if (hwnd_) {
            RECT cli{};
            GetClientRect(hwnd_, &cli);
            StudioGeometry gm = CalcStudioGeom(cli.right, cli.bottom, static_cast<int>(dpi_));
            double visSec = std::max(1.0, static_cast<double>(gm.tlViewRc.right - gm.tlViewRc.left) / studioPxPerSec_);
            // PaintStudio ile aynı üst sınır
            const double maxScroll = std::max(0.0, StudioTotalDuration() + 4.0 - (gm.tlViewRc.right - gm.tlViewRc.left) / studioPxPerSec_);
            if (studioPlayheadSec_ > studioTimelineScrollSec_ + visSec * 0.92) {
                studioTimelineScrollSec_ = std::max(0.0, std::min(studioPlayheadSec_ - visSec * 0.25, maxScroll));
            } else if (studioPlayheadSec_ < studioTimelineScrollSec_) {
                studioTimelineScrollSec_ = std::max(0.0, std::min(studioPlayheadSec_ - 0.5, maxScroll));
            }
            if (hidVideoWindow) InvalidateRect(hwnd_, &gm.stageRc, FALSE);
            RECT tlRedraw{ 0, gm.toolY, cli.right, cli.bottom };
            InvalidateRect(hwnd_, &tlRedraw, FALSE);
        }
        return;
    }

    studioGapLastTickMs_ = 0;
    if (studioLoadedClipIdx_ != curIdx) {
        studioLayerValid_ = false;
        studioPlayheadFastTick_ = false;
        SyncStudioMediaState(true);
        return;
    }
    if (!studioPlayer_ || !studioVideoReady_) return;
    if (studioRatePending_) {
        if (GetTickCount64() < studioRatePendingUntilMs_) return;
        studioRatePending_ = false;
        studioPlayer_->UpdateVideo();
        studioPlayer_->Play();
    }

    const auto& clip = studioClips_[static_cast<size_t>(curIdx)];
    if (studioSeekPending_) {
        if (GetTickCount64() < studioIgnoreEndUntilMs_) {
            if (hwnd_) {
                RECT cli{};
                GetClientRect(hwnd_, &cli);
                StudioGeometry gm = CalcStudioGeom(cli.right, cli.bottom, static_cast<int>(dpi_));
                RECT tlRedraw{ 0, gm.toolY, cli.right, cli.bottom };
                studioPlayheadFastTick_ = studioLayerValid_;
                InvalidateRect(hwnd_, &tlRedraw, FALSE);
            }
            return;
        }
        studioSeekPending_ = false;
    }

    double localPos = clip.trimStartSec;
    PROPVARIANT pos;
    PropVariantInit(&pos);
    if (SUCCEEDED(studioPlayer_->GetPosition(MFP_POSITIONTYPE_100NS, &pos)) && pos.vt == VT_I8) {
        localPos = static_cast<double>(pos.hVal.QuadPart) / 1e7;
    }
    PropVariantClear(&pos);

    const double clipStartOut = std::max(0.0, clip.timelineStartSec);
    int curOvIdx = -1; double tmpOvL = 0.0, tmpOvS = 0.0;
    const bool hasOvNow = MapTimelineToOverlayClip(studioPlayheadSec_, curOvIdx, tmpOvL, tmpOvS) && curOvIdx >= 0;
    if (!hasOvNow) curOvIdx = -1;
    int curFrmIdx = -1;
    ResolveFrameAt(studioFrames_, studioPlayheadSec_, &curFrmIdx);
    bool curHasMus = false;
    for (const auto& m : studioMusic_) {
        if (studioPlayheadSec_ >= m.timelineStartSec && studioPlayheadSec_ < m.timelineStartSec + m.durationSec - 0.04) {
            curHasMus = (m.volPct > 0);
            break;
        }
    }

    bool ovOrFrmChanged = false;
    if (GetTickCount64() >= studioIgnoreEndUntilMs_ && localPos >= clip.trimEndSec - 0.04) {
        studioLayerValid_ = false;
        studioPlayheadFastTick_ = false;
        AdvancePastStudioClip(curIdx);
    } else {
        double relLocal = std::max(0.0, std::min(clip.trimEndSec - clip.trimStartSec, localPos - clip.trimStartSec));
        studioPlayheadSec_ = clipStartOut + relLocal / std::max(0.5, clip.speed);
        ovOrFrmChanged = (curOvIdx != studioTickLastOvIdx_) || (curFrmIdx != studioTickLastFrmIdx_);
        const bool boundaryChanged = ovOrFrmChanged || (curHasMus != studioTickLastHasMus_);
        studioTickLastOvIdx_ = curOvIdx;
        studioTickLastFrmIdx_ = curFrmIdx;
        studioTickLastHasMus_ = curHasMus;
        ULONGLONG nowSync = GetTickCount64();
        if (boundaryChanged || nowSync - studioLastPeriodicSyncMs_ >= 180) {
            studioLastPeriodicSyncMs_ = nowSync;
            SyncStudioMediaState(false);
        } else if (curOvIdx >= 0 || studioLastFxActive_) {
            SyncStudioVideoFrameRect();
        }
    }

    // Auto-scroll timeline to keep playhead visible
    if (hwnd_) {
        RECT cli{};
        GetClientRect(hwnd_, &cli);
        StudioGeometry gm = CalcStudioGeom(cli.right, cli.bottom, static_cast<int>(dpi_));
        double visSec = std::max(1.0, static_cast<double>(gm.tlViewRc.right - gm.tlViewRc.left) / studioPxPerSec_);
        bool scrolled = false;
        // PaintStudio ile aynı üst sınır; yoksa sona yakın her tik tam yeniden çizim yapar
        const double maxScroll = std::max(0.0, StudioTotalDuration() + 4.0 - (gm.tlViewRc.right - gm.tlViewRc.left) / studioPxPerSec_);
        const double oldScroll = studioTimelineScrollSec_;
        if (studioPlayheadSec_ > studioTimelineScrollSec_ + visSec * 0.92) {
            studioTimelineScrollSec_ = std::max(0.0, std::min(studioPlayheadSec_ - visSec * 0.25, maxScroll));
            scrolled = std::abs(studioTimelineScrollSec_ - oldScroll) > 1e-6;
        } else if (studioPlayheadSec_ < studioTimelineScrollSec_) {
            studioTimelineScrollSec_ = std::max(0.0, std::min(studioPlayheadSec_ - 0.5, maxScroll));
            scrolled = std::abs(studioTimelineScrollSec_ - oldScroll) > 1e-6;
        }
        bool fxNow = false;
        for (const auto& fx : studioTransitions_) {
            double halfW = std::max(0.15, fx.durationSec) * 0.5;
            if (studioPlayheadSec_ >= fx.timelineSec - halfW && studioPlayheadSec_ <= fx.timelineSec + halfW) {
                fxNow = true;
                break;
            }
        }
        if (fxNow || studioLastFxActive_) {
            SyncStudioFxOverlay();
        }
        const bool fxEdgeChanged = (fxNow != studioLastFxActive_);
        if (fxEdgeChanged) {
            studioLastFxActive_ = fxNow;
            InvalidateRect(hwnd_, &gm.stageRc, FALSE);
        }
        const bool needLayerRebuild = scrolled || ovOrFrmChanged || !studioLayerValid_;
        if (needLayerRebuild) {
            studioLayerValid_ = false;
            studioPlayheadFastTick_ = false;
            InvalidateRect(hwnd_, nullptr, FALSE);
        } else {
            studioPlayheadFastTick_ = true;
            RECT tlRedraw{ 0, gm.toolY, cli.right, cli.bottom };
            InvalidateRect(hwnd_, &tlRedraw, FALSE);
        }
    }
}

void MainWindow::StudioAddClipFromLibrary(size_t rawClipIdx) {
    if (trimBusy_ || rawClipIdx >= clips_.size()) return;
    const auto& src = clips_[rawClipIdx];
    StudioClipItem item;
    if (!BuildStudioClipItem(src.filePath, BaseNameNoExt(src.fileName), src.durationSeconds, item)) return;
    double v1End = 0.0;
    for (const auto& sc : studioClips_) v1End = std::max(v1End, std::max(0.0, sc.timelineStartSec) + ClipOutDur(sc));
    item.timelineStartSec = v1End;
    for (const auto& existing : studioClips_) {
        if (existing.waveLoaded && _wcsicmp(existing.path.c_str(), src.filePath.c_str()) == 0) {
            item.waveLoaded = true; item.wavePeaks = existing.wavePeaks; break;
        }
    }
    if (!item.waveLoaded) {
        for (const auto& existing : studioOverlayClips_) {
            if (existing.waveLoaded && _wcsicmp(existing.path.c_str(), src.filePath.c_str()) == 0) {
                item.waveLoaded = true; item.wavePeaks = existing.wavePeaks; break;
            }
        }
    }

    studioClips_.push_back(std::move(item));
    studioSelClip_ = static_cast<int>(studioClips_.size()) - 1;
    studioSelOverlay_ = -1;
    studioSelMusic_ = -1;
    studioSelFx_ = -1;
    studioSelFrame_ = -1;

    RECT cli{};
    if (hwnd_) GetClientRect(hwnd_, &cli);
    UpdateStudioLayout(cli.right, cli.bottom);
    StartStudioWaveformWorker();
    if (cli.right > 0 && cli.bottom > 0) {
        const StudioGeometry gm = CalcStudioGeom(cli.right, cli.bottom, static_cast<int>(dpi_));
        double visSec = std::max(1.0, static_cast<double>(gm.tlViewRc.right - gm.tlViewRc.left - S(44)) / studioPxPerSec_);
        if (studioClips_.size() == 1 || StudioTotalDuration() > studioTimelineScrollSec_ + visSec) {
            StudioFitZoomToView(cli.right, cli.bottom);
        }
    }
    if (studioClips_.size() == 1 && studioOverlayClips_.empty()) {
        studioPlayheadSec_ = 0.0;
        SyncStudioMediaState(true);
    } else if (MapTimelineToClip(studioPlayheadSec_, studioLoadedClipIdx_, v1End, v1End)) {
        studioLoadedClipIdx_ = -1;
        SyncStudioMediaState(false);
    }
    studioLayerValid_ = false;
    studioPlayheadFastTick_ = false;
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::StudioAddClipToOverlay(size_t rawClipIdx) {
    if (trimBusy_ || rawClipIdx >= clips_.size()) return;
    const auto& src = clips_[rawClipIdx];
    StudioClipItem item;
    if (!BuildStudioClipItem(src.filePath, BaseNameNoExt(src.fileName), src.durationSeconds, item)) return;
    item.timelineStartSec = std::max(0.0, studioPlayheadSec_);
    item.pipScale = 0.38;
    item.pipCenterX = 0.77;
    item.pipCenterY = 0.72;
    for (const auto& existing : studioClips_) {
        if (existing.waveLoaded && _wcsicmp(existing.path.c_str(), src.filePath.c_str()) == 0) {
            item.waveLoaded = true; item.wavePeaks = existing.wavePeaks; break;
        }
    }
    if (!item.waveLoaded) {
        for (const auto& existing : studioOverlayClips_) {
            if (existing.waveLoaded && _wcsicmp(existing.path.c_str(), src.filePath.c_str()) == 0) {
                item.waveLoaded = true; item.wavePeaks = existing.wavePeaks; break;
            }
        }
    }

    studioOverlayClips_.push_back(std::move(item));
    studioSelOverlay_ = static_cast<int>(studioOverlayClips_.size()) - 1;
    studioSelClip_ = -1;
    studioSelMusic_ = -1;
    studioSelFx_ = -1;
    studioSelFrame_ = -1;
    studioLoadedOverlayIdx_ = -1;

    SetFooterMessage(L"Üst katmana (V2) eklendi: Sahneden köşeleriyle küçültüp büyütebilir, istediğiniz saniyeye sürükleyebilirsiniz.");

    RECT cli{};
    if (hwnd_) GetClientRect(hwnd_, &cli);
    UpdateStudioLayout(cli.right, cli.bottom);
    StartStudioWaveformWorker();
    if (cli.right > 0 && cli.bottom > 0) {
        const StudioGeometry gm = CalcStudioGeom(cli.right, cli.bottom, static_cast<int>(dpi_));
        double visSec = std::max(1.0, static_cast<double>(gm.tlViewRc.right - gm.tlViewRc.left - S(44)) / studioPxPerSec_);
        if (StudioTotalDuration() > studioTimelineScrollSec_ + visSec) {
            StudioFitZoomToView(cli.right, cli.bottom);
        }
    }
    SyncStudioMediaState(true);
    studioLayerValid_ = false;
    studioPlayheadFastTick_ = false;
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::StudioToggleSelectedClipTrack() {
    if (trimBusy_) return;
    if (studioSelClip_ >= 0 && studioSelClip_ < static_cast<int>(studioClips_.size())) {
        StudioClipItem mv = std::move(studioClips_[static_cast<size_t>(studioSelClip_)]);
        studioClips_.erase(studioClips_.begin() + studioSelClip_);
        studioLoadedClipIdx_ = -1;
        studioLoadedClipPath_.clear();
        mv.pipScale = std::max(0.20, std::min(1.0, mv.pipScale >= 0.99 ? 0.38 : mv.pipScale));
        studioOverlayClips_.push_back(std::move(mv));
        studioSelOverlay_ = static_cast<int>(studioOverlayClips_.size()) - 1;
        studioSelClip_ = -1;
        studioLoadedOverlayIdx_ = -1;
        SetFooterMessage(L"Klip üst katmana (V2) taşındı: Köşelerinden küçültüp büyütebilirsiniz.");
    } else if (studioSelOverlay_ >= 0 && studioSelOverlay_ < static_cast<int>(studioOverlayClips_.size())) {
        StudioClipItem mv = std::move(studioOverlayClips_[static_cast<size_t>(studioSelOverlay_)]);
        studioOverlayClips_.erase(studioOverlayClips_.begin() + studioSelOverlay_);
        studioLoadedOverlayIdx_ = -1;
        studioLoadedOverlayPath_.clear();
        double v1End = 0.0;
        for (const auto& sc : studioClips_) v1End = std::max(v1End, std::max(0.0, sc.timelineStartSec) + ClipOutDur(sc));
        if (mv.timelineStartSec < v1End) mv.timelineStartSec = v1End;
        studioClips_.push_back(std::move(mv));
        studioSelClip_ = static_cast<int>(studioClips_.size()) - 1;
        studioSelOverlay_ = -1;
        studioLoadedClipIdx_ = -1;
        SetFooterMessage(L"Klip ana video şeridine (V1) taşındı.");
    }
    RECT cli{};
    if (hwnd_) GetClientRect(hwnd_, &cli);
    UpdateStudioLayout(cli.right, cli.bottom);
    SyncStudioMediaState(true);
    studioLayerValid_ = false;
    studioPlayheadFastTick_ = false;
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::StudioAddMusicFile(const std::wstring& givenPath) {
    if (trimBusy_) return;
    std::wstring chosen = givenPath;
    if (chosen.empty()) {
        ComPtr<IFileOpenDialog> dlg;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(dlg.Put()))) || !dlg) return;
        COMDLG_FILTERSPEC spec[] = {
            { L"Ses Dosyaları (*.mp3;*.wav;*.m4a;*.aac;*.flac)", L"*.mp3;*.wav;*.m4a;*.aac;*.flac" },
            { L"Tüm Dosyalar (*.*)", L"*.*" }
        };
        dlg->SetFileTypes(2, spec);
        dlg->SetTitle(L"Zaman Çizelgesine Müzik / MP3 Ekle");
        if (SUCCEEDED(dlg->Show(hwnd_))) {
            ComPtr<IShellItem> item;
            if (SUCCEEDED(dlg->GetResult(item.Put())) && item) {
                PWSTR psz = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &psz)) && psz) {
                    chosen = psz;
                    CoTaskMemFree(psz);
                }
            }
        }
    }
    if (chosen.empty()) return;

    double dur = 0.0;
    if (!ProbeAudioFileDuration(chosen, dur) || dur <= 0.2) {
        SetFooterMessage(L"Seçilen müzik dosyası okunamadı.");
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    StudioMusicItem mus;
    mus.path = chosen;
    mus.name = BaseNameNoExt(chosen);
    mus.sourceDurSec = dur;
    mus.timelineStartSec = studioPlayheadSec_;
    mus.trimStartSec = 0.0;
    double vidDur = StudioTotalDuration();
    mus.durationSec = (vidDur > 1.0) ? std::min(dur, std::max(2.0, vidDur - mus.timelineStartSec)) : std::min(dur, 30.0);
    mus.volPct = 85;
    mus.fadeIn = true;
    mus.fadeOut = true;

    studioMusic_.push_back(std::move(mus));
    studioLayerValid_ = false;
    studioPlayheadFastTick_ = false;
    studioSelMusic_ = static_cast<int>(studioMusic_.size()) - 1;
    studioSelClip_ = -1;

    bool seen = false;
    for (const auto& r : studioRecentAudio_) {
        if (_wcsicmp(r.c_str(), chosen.c_str()) == 0) { seen = true; break; }
    }
    if (!seen) studioRecentAudio_.push_back(chosen);

    StartStudioWaveformWorker();
    SetFooterMessage(L"Müzik eklendi: Çubuğu sürükleyip istediğiniz saniyeye yerleştirebilirsiniz.");
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::StudioSplitAtPlayhead() {
    if (trimBusy_ || studioClips_.empty()) return;
    int idx = -1;
    double localSec = 0.0, clipStartOut = 0.0;
    if (!MapTimelineToClip(studioPlayheadSec_, idx, localSec, clipStartOut) || idx < 0) return;

    StudioClipItem orig = studioClips_[static_cast<size_t>(idx)];
    if (localSec <= orig.trimStartSec + 0.25 || localSec >= orig.trimEndSec - 0.25) {
        SetFooterMessage(L"Bölmek için oynatma imlecini klibin ortalarına getirin.");
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    StudioClipItem rightPart = orig;
    orig.trimEndSec = localSec;
    rightPart.trimStartSec = localSec;
    rightPart.timelineStartSec = std::max(0.0, orig.timelineStartSec) + ClipOutDur(orig);
    studioClips_[static_cast<size_t>(idx)] = orig;
    studioClips_.insert(studioClips_.begin() + idx + 1, std::move(rightPart));
    studioSelClip_ = idx + 1;
    studioSelMusic_ = -1;
    studioLoadedClipIdx_ = -1;
    studioHoverClipIdx_ = -1;
    studioHoverClipSide_ = 0;
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::StudioDeleteSelection() {
    if (trimBusy_) return;
    studioHoverClipIdx_ = -1;
    studioHoverClipSide_ = 0;
    studioHoverOverlayIdx_ = -1;
    studioHoverOverlaySide_ = 0;
    studioHoverMusicIdx_ = -1;
    studioHoverMusicSide_ = 0;
    studioHoverFxIdx_ = -1;
    studioHoverFrameIdx_ = -1;
    studioHoverFrameSide_ = 0;
    if (studioSelFrame_ >= 0 && studioSelFrame_ < static_cast<int>(studioFrames_.size())) {
        studioFrames_.erase(studioFrames_.begin() + studioSelFrame_);
        studioSelFrame_ = studioFrames_.empty() ? -1 : std::min(studioSelFrame_, static_cast<int>(studioFrames_.size()) - 1);
        if (studioSelFrame_ < 0 && studioSelFx_ < 0 && studioSelMusic_ < 0 && studioSelOverlay_ < 0 && !studioClips_.empty()) studioSelClip_ = 0;
        SyncStudioVideoFrameRect();
    } else if (studioSelFx_ >= 0 && studioSelFx_ < static_cast<int>(studioTransitions_.size())) {
        studioTransitions_.erase(studioTransitions_.begin() + studioSelFx_);
        studioSelFx_ = studioTransitions_.empty() ? -1 : std::min(studioSelFx_, static_cast<int>(studioTransitions_.size()) - 1);
        if (studioSelFx_ < 0 && studioSelMusic_ < 0 && studioSelOverlay_ < 0 && !studioClips_.empty()) studioSelClip_ = 0;
        SyncStudioFxOverlay();
    } else if (studioSelMusic_ >= 0 && studioSelMusic_ < static_cast<int>(studioMusic_.size())) {
        studioMusic_.erase(studioMusic_.begin() + studioSelMusic_);
        if (studioMusicPlayer_) studioMusicPlayer_->Pause();
        studioLoadedMusicPath_.clear();
        studioSelMusic_ = studioMusic_.empty() ? -1 : std::min(studioSelMusic_, static_cast<int>(studioMusic_.size()) - 1);
        if (studioSelMusic_ < 0 && studioSelOverlay_ < 0 && !studioClips_.empty()) studioSelClip_ = 0;
    } else if (studioSelOverlay_ >= 0 && studioSelOverlay_ < static_cast<int>(studioOverlayClips_.size())) {
        studioOverlayClips_.erase(studioOverlayClips_.begin() + studioSelOverlay_);
        studioLoadedOverlayIdx_ = -1;
        studioLoadedOverlayPath_.clear();
        if (studioOverlayPlayer_) studioOverlayPlayer_->Pause();
        double tot = StudioTotalDuration();
        if (studioPlayheadSec_ > tot) studioPlayheadSec_ = tot;
        studioSelOverlay_ = studioOverlayClips_.empty() ? -1 : std::min(studioSelOverlay_, static_cast<int>(studioOverlayClips_.size()) - 1);
        if (studioSelOverlay_ < 0 && !studioClips_.empty()) studioSelClip_ = 0;
        RECT cli{};
        if (hwnd_) GetClientRect(hwnd_, &cli);
        UpdateStudioLayout(cli.right, cli.bottom);
        SyncStudioMediaState(true);
    } else if (studioSelClip_ >= 0 && studioSelClip_ < static_cast<int>(studioClips_.size())) {
        studioClips_.erase(studioClips_.begin() + studioSelClip_);
        studioLoadedClipIdx_ = -1;
        studioLoadedClipPath_.clear();
        if (studioMicPlayer_) studioMicPlayer_->Pause();
        double tot = StudioTotalDuration();
        if (studioPlayheadSec_ > tot) studioPlayheadSec_ = tot;
        studioSelClip_ = studioClips_.empty() ? -1 : std::min(studioSelClip_, static_cast<int>(studioClips_.size()) - 1);
        if (studioSelClip_ < 0 && !studioOverlayClips_.empty()) studioSelOverlay_ = 0;
        RECT cli{};
        if (hwnd_) GetClientRect(hwnd_, &cli);
        UpdateStudioLayout(cli.right, cli.bottom);
        SyncStudioMediaState(true);
    }
    studioLayerValid_ = false;
    studioPlayheadFastTick_ = false;
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::StudioMoveSelectedClip(int dir) {
    if (trimBusy_ || studioSelClip_ < 0 || studioSelClip_ >= static_cast<int>(studioClips_.size())) return;
    int next = studioSelClip_ + dir;
    if (next < 0 || next >= static_cast<int>(studioClips_.size())) return;
    int earlyIdx = std::min(studioSelClip_, next);
    int lateIdx = earlyIdx + 1;
    double earlyStart = std::max(0.0, studioClips_[static_cast<size_t>(earlyIdx)].timelineStartSec);
    double oldEarlyEnd = earlyStart + ClipOutDur(studioClips_[static_cast<size_t>(earlyIdx)]);
    double gapBetween = std::max(0.0, studioClips_[static_cast<size_t>(lateIdx)].timelineStartSec - oldEarlyEnd);
    std::swap(studioClips_[static_cast<size_t>(earlyIdx)], studioClips_[static_cast<size_t>(lateIdx)]);
    studioClips_[static_cast<size_t>(earlyIdx)].timelineStartSec = earlyStart;
    studioClips_[static_cast<size_t>(lateIdx)].timelineStartSec =
        earlyStart + ClipOutDur(studioClips_[static_cast<size_t>(earlyIdx)]) + gapBetween;
    studioSelClip_ = next;
    studioLoadedClipIdx_ = -1;
    SyncStudioMediaState(true);
    studioLayerValid_ = false;
    studioPlayheadFastTick_ = false;
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::StudioCycleClipSpeed() {
    if (trimBusy_) return;
    auto cycleSpd = [](StudioClipItem& c) {
        if (c.speed < 0.75) c.speed = 1.0;
        else if (c.speed < 1.25) c.speed = 1.5;
        else if (c.speed < 1.75) c.speed = 2.0;
        else c.speed = 0.5;
    };
    if (studioSelOverlay_ >= 0 && studioSelOverlay_ < static_cast<int>(studioOverlayClips_.size())) {
        cycleSpd(studioOverlayClips_[static_cast<size_t>(studioSelOverlay_)]);
        studioOverlayNextSeekMs_ = 0;
    } else if (studioSelClip_ >= 0 && studioSelClip_ < static_cast<int>(studioClips_.size())) {
        auto& selC = studioClips_[static_cast<size_t>(studioSelClip_)];
        const double oldSpd = std::max(0.5, selC.speed);
        const double cStart = std::max(0.0, selC.timelineStartSec);
        const double prevClipEnd = cStart + ClipOutDur(selC);
        const bool phInClip = (studioPlayheadSec_ >= cStart && studioPlayheadSec_ <= prevClipEnd + 1e-4);
        const double curLocal = selC.trimStartSec + (studioPlayheadSec_ - cStart) * oldSpd;
        cycleSpd(selC);
        if (phInClip) {
            double newOutDur = ClipOutDur(selC);
            studioPlayheadSec_ = cStart + std::max(0.0, std::min(newOutDur, (curLocal - selC.trimStartSec) / std::max(0.5, selC.speed)));
        }
        for (size_t j = static_cast<size_t>(studioSelClip_) + 1; j < studioClips_.size(); ++j) {
            double prevEnd = std::max(0.0, studioClips_[j - 1].timelineStartSec) + ClipOutDur(studioClips_[j - 1]);
            studioClips_[j].timelineStartSec = std::max(studioClips_[j].timelineStartSec, prevEnd);
        }
    } else {
        return;
    }
    studioPlayheadSec_ = std::min(studioPlayheadSec_, StudioTotalDuration());
    SyncStudioMediaState(false);
    studioLayerValid_ = false;
    studioPlayheadFastTick_ = false;
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::StudioTogglePlayPause() {
    if (!studioOpen_ || trimBusy_ || (studioClips_.empty() && studioOverlayClips_.empty())) return;
    studioPlaying_ = !studioPlaying_;
    if (studioPlaying_) {
        double tot = StudioTotalDuration();
        if (studioPlayheadSec_ >= tot - 0.08) studioPlayheadSec_ = 0.0;
        studioGapLastTickMs_ = GetTickCount64();
        SyncStudioMediaState(true);
        if (hwnd_) SetTimer(hwnd_, ui::TIMER_PLAYER_ID, 33, nullptr);
    } else {
        studioGapLastTickMs_ = 0;
        if (studioPlayer_) studioPlayer_->Pause();
        if (studioMicPlayer_) studioMicPlayer_->Pause();
        if (studioOverlayPlayer_) studioOverlayPlayer_->Pause();
        if (studioMusicPlayer_) studioMusicPlayer_->Pause();
    }
    studioLayerValid_ = false;
    studioPlayheadFastTick_ = false;
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::StudioSeekTimeline(double targetSec, bool syncAudio) {
    double tot = StudioTotalDuration();
    studioPlayheadSec_ = std::max(0.0, std::min(tot, targetSec));
    studioGapLastTickMs_ = studioPlaying_ ? GetTickCount64() : 0;
    studioLayerValid_ = false;
    studioPlayheadFastTick_ = false;
    SyncStudioVideoFrameRect();
    SyncStudioFxOverlay();
    if (syncAudio) SyncStudioMediaState(true);
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::AdvancePastStudioClip(int curIdx) {
    studioLayerValid_ = false;
    studioPlayheadFastTick_ = false;
    if (curIdx < 0 || curIdx >= static_cast<int>(studioClips_.size())) {
        studioPlaying_ = false;
        studioGapLastTickMs_ = 0;
        studioPlayheadSec_ = StudioTotalDuration();
        if (studioPlayer_) studioPlayer_->Pause();
        if (studioMicPlayer_) studioMicPlayer_->Pause();
        if (studioOverlayPlayer_) studioOverlayPlayer_->Pause();
        if (studioMusicPlayer_) studioMusicPlayer_->Pause();
        SyncStudioFxOverlay();
        return;
    }
    const auto& clip = studioClips_[static_cast<size_t>(curIdx)];
    const double clipEndTl = std::max(0.0, clip.timelineStartSec) + ClipOutDur(clip);
    if (curIdx + 1 < static_cast<int>(studioClips_.size())) {
        if (clip.trimEndSec >= clip.sourceDurSec - 0.15) {
            studioLoadedClipPath_.clear();
        }
        const auto& nextClip = studioClips_[static_cast<size_t>(curIdx) + 1];
        if (nextClip.timelineStartSec > clipEndTl + 0.03) {
            studioLoadedClipIdx_ = -1;
            studioPlayheadSec_ = clipEndTl + 0.002;
            studioGapLastTickMs_ = GetTickCount64();
            if (studioPlayer_) studioPlayer_->Pause();
            if (studioMicPlayer_) studioMicPlayer_->Pause();
            if (studioVideoHwnd_) ShowWindow(studioVideoHwnd_, SW_HIDE);
            SyncStudioMediaState(false);
        } else {
            studioGapLastTickMs_ = 0;
            studioPlayheadSec_ = std::max(clipEndTl, nextClip.timelineStartSec) + 0.001;
            SyncStudioMediaState(true);
        }
    } else if (StudioTotalDuration() > clipEndTl + 0.04) {
        studioLoadedClipIdx_ = -1;
        studioPlayheadSec_ = clipEndTl + 0.002;
        studioGapLastTickMs_ = GetTickCount64();
        if (studioPlayer_) studioPlayer_->Pause();
        if (studioMicPlayer_) studioMicPlayer_->Pause();
        if (studioVideoHwnd_) ShowWindow(studioVideoHwnd_, SW_HIDE);
        SyncStudioMediaState(false);
    } else {
        studioPlaying_ = false;
        studioGapLastTickMs_ = 0;
        studioPlayheadSec_ = StudioTotalDuration();
        if (studioPlayer_) studioPlayer_->Pause();
        if (studioMicPlayer_) studioMicPlayer_->Pause();
        if (studioOverlayPlayer_) studioOverlayPlayer_->Pause();
        if (studioMusicPlayer_) studioMusicPlayer_->Pause();
        SyncStudioFxOverlay();
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void MainWindow::StartStudioRender() {
    if (trimBusy_ || (studioClips_.empty() && studioOverlayClips_.empty())) return;
    if (trimThread_.joinable()) trimThread_.join();

    // Release preview players and waveform readers cleanly so source files have zero contention during encode
    StopStudioWaveformWorker();
    studioPlaying_ = false;
    studioLayerValid_ = false;
    studioPlayheadFastTick_ = false;
    ++studioGen_;
    auto releasePlayer = [](StudioMpCallback*& cb, IMFPMediaPlayer*& mp) {
        if (cb) { cb->Detach(); cb->Release(); cb = nullptr; }
        if (mp) { mp->Shutdown(); mp->Release(); mp = nullptr; }
    };
    releasePlayer(studioVideoCb_, studioPlayer_);
    releasePlayer(studioAudioCb_, studioMusicPlayer_);
    releasePlayer(studioMicCb_, studioMicPlayer_);
    releasePlayer(studioOverlayCb_, studioOverlayPlayer_);
    studioVideoReady_ = false;
    studioAudioReady_ = false;
    studioMicReady_ = false;
    studioOverlayReady_ = false;
    studioLoadedClipPath_.clear();
    studioLoadedMusicPath_.clear();
    studioLoadedMicPath_.clear();
    studioLoadedOverlayPath_.clear();
    studioAppliedVol_ = -1.0f;
    studioAppliedMute_ = -1;
    studioAppliedRate_ = -1.0f;
    studioAppliedMusVol_ = -1.0f;
    studioAppliedMicVol_ = -1.0f;
    studioAppliedMicMute_ = -1;
    studioAppliedMicRate_ = -1.0f;
    studioAppliedOverlayVol_ = -1.0f;
    studioAppliedOverlayMute_ = -1;
    studioAppliedOverlayRate_ = -1.0f;
    studioLastFxActive_ = false;
    if (studioVideoHwnd_) ShowWindow(studioVideoHwnd_, SW_HIDE);
    if (studioOverlayVideoHwnd_) ShowWindow(studioOverlayVideoHwnd_, SW_HIDE);
    SyncStudioFxOverlay();

    trimCancel_.store(false);
    trimBusy_ = true;

    const std::wstring refPath = !studioClips_.empty() ? studioClips_[0].path : studioOverlayClips_[0].path;
    std::wstring outDir = app_.Config().outputDir;
    if (outDir.empty()) {
        size_t sl = refPath.find_last_of(L"\\/");
        if (sl != std::wstring::npos) outDir = refPath.substr(0, sl);
    }
    const std::wstring outPath = BuildMontageOutputPath(outDir);

    ClipEditSpec editSpec;
    editSpec.dstPath = outPath;
    editSpec.fadeTransitions = studioFade_;
    editSpec.vertical916 = studioVertical916_;
    editSpec.targetSizeMb = studioTargetMb_;
    for (const auto& c : studioClips_) {
        MontageSegmentSpec ms;
        ms.path = c.path;
        ms.startSec = c.trimStartSec;
        ms.endSec = c.trimEndSec;
        ms.speed = c.speed;
        ms.gameVolPct = c.gameVolPct;
        ms.micVolPct = c.micVolPct;
        ms.timelineStartSec = std::max(0.0, c.timelineStartSec);
        ms.track = 0;
        editSpec.montageSegments.push_back(std::move(ms));
    }
    for (const auto& ov : studioOverlayClips_) {
        MontageSegmentSpec ms;
        ms.path = ov.path;
        ms.startSec = ov.trimStartSec;
        ms.endSec = ov.trimEndSec;
        ms.speed = ov.speed;
        ms.gameVolPct = ov.gameVolPct;
        ms.micVolPct = ov.micVolPct;
        ms.timelineStartSec = std::max(0.0, ov.timelineStartSec);
        ms.track = 1;
        ms.centerX = ov.pipCenterX;
        ms.centerY = ov.pipCenterY;
        ms.scale = ov.pipScale;
        editSpec.montageSegments.push_back(std::move(ms));
    }
    for (const auto& m : studioMusic_) {
        MontageMusicTrackSpec mt;
        mt.path = m.path;
        mt.timelineStartSec = m.timelineStartSec;
        mt.trimStartSec = m.trimStartSec;
        mt.durationSec = m.durationSec;
        mt.volPct = m.volPct;
        mt.fadeIn = m.fadeIn;
        mt.fadeOut = m.fadeOut;
        editSpec.musicTracks.push_back(std::move(mt));
    }
    for (const auto& fx : studioTransitions_) {
        MontageTransitionSpec ts;
        ts.type = fx.type;
        ts.timelineSec = fx.timelineSec;
        ts.durationSec = fx.durationSec;
        editSpec.transitions.push_back(ts);
    }
    for (const auto& fr : studioFrames_) {
        if (fr.scale < 0.995 && fr.endSec > fr.startSec + 0.05) {
            editSpec.frameTransforms.push_back(fr);
        }
    }

    SetFooterMessage(L"Montaj render alınıyor, lütfen bekleyin...");
    HWND target = hwnd_;
    trimThread_ = std::thread([this, target, outPath, editSpec]() {
        ComScope com(COINIT_MULTITHREADED);
        std::string errUtf8;
        bool ok = EditMp4Clip(editSpec, errUtf8, &trimCancel_);
        auto* msg = new ui::TrimDoneMsg{};
        if (trimCancel_.load()) {
            DeleteFileW(outPath.c_str());
            msg->ok = false;
            msg->message = L"Render iptal edildi.";
        } else {
            msg->ok = ok;
            msg->replaceOriginal = false;
            msg->origPath = editSpec.montageSegments.empty() ? L"" : editSpec.montageSegments[0].path;
            msg->outPath = outPath;
            if (!ok) {
                Logger::Log("StartStudioRender failed: %s", errUtf8.c_str());
                int wlen = MultiByteToWideChar(CP_UTF8, 0, errUtf8.c_str(), -1, nullptr, 0);
                std::wstring werr(wlen > 0 ? wlen - 1 : 0, L'\0');
                if (wlen > 1) MultiByteToWideChar(CP_UTF8, 0, errUtf8.c_str(), -1, &werr[0], wlen);
                msg->message = L"Render başarısız: " + werr;
            }
        }
        if (!PostMessageW(target, ui::WM_MW_TRIM_DONE, 0, reinterpret_cast<LPARAM>(msg))) {
            delete msg;
        }
    });
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

bool MainWindow::HandleStudioAppMessage(UINT msg, WPARAM /*wParam*/, LPARAM lParam, LRESULT& outRes) {
    if (msg == ui::WM_MW_STUDIO_VIDEO_EV) {
        auto* ev = reinterpret_cast<StudioMpEventMsg*>(lParam);
        if (ev) {
            if (ev->gen == studioGen_.load() && studioOpen_) {
                if (ev->role == 0 && studioPlayer_) {
                    if (ev->type == MFP_EVENT_TYPE_MEDIAITEM_SET) {
                        studioVideoReady_ = true;
                        int idx = studioLoadedClipIdx_;
                        if (idx >= 0 && idx < static_cast<int>(studioClips_.size())) {
                            const auto& c = studioClips_[static_cast<size_t>(idx)];
                            float gVol = 1.0f, mVol = 0.0f;
                            bool gMute = false, mMute = true, splitMic = false;
                            ComputeClipPreviewAudio(c, gVol, gMute, mVol, mMute, splitMic);
                            float wantRate = static_cast<float>(c.speed);
                            studioPlayer_->SetVolume(gVol);
                            studioPlayer_->SetMute(gMute ? TRUE : FALSE);
                            studioAppliedVol_ = gVol;
                            studioAppliedMute_ = gMute ? 1 : 0;
                            studioAppliedRate_ = -1.0f;
                            ApplyPlayerRateSafe(studioPlayer_, wantRate, studioAppliedRate_, &studioRatePending_);
                            if (studioRatePending_) studioRatePendingUntilMs_ = GetTickCount64() + 260;
                        }
                        if (studioPendingSeekSec_ > 0.01) {
                            PROPVARIANT sp;
                            PropVariantInit(&sp);
                            sp.vt = VT_I8;
                            sp.hVal.QuadPart = static_cast<LONGLONG>(studioPendingSeekSec_ * 1e7);
                            studioSeekPending_ = true;
                            studioIgnoreEndUntilMs_ = GetTickCount64() + 550;
                            if (FAILED(studioPlayer_->SetPosition(MFP_POSITIONTYPE_100NS, &sp))) {
                                studioSeekPending_ = false;
                            }
                            PropVariantClear(&sp);
                        } else {
                            studioSeekPending_ = false;
                            studioIgnoreEndUntilMs_ = GetTickCount64() + 180;
                        }
                        studioPendingSeekSec_ = -1.0;
                        studioPlayer_->UpdateVideo();
                        if (studioPlaying_ && !studioRatePending_) studioPlayer_->Play();
                        else if (!studioPlaying_) studioPlayer_->Pause();
                    } else if (ev->type == MFP_EVENT_TYPE_POSITION_SET) {
                        studioSeekPending_ = false;
                        studioIgnoreEndUntilMs_ = GetTickCount64() + 120;
                        if (!studioPlaying_) studioPlayer_->UpdateVideo();
                    } else if (ev->type == MFP_EVENT_TYPE_RATE_SET) {
                        if (studioRatePending_) {
                            studioRatePending_ = false;
                            studioIgnoreEndUntilMs_ = GetTickCount64() + 180;
                            studioPlayer_->UpdateVideo();
                            if (studioPlaying_) studioPlayer_->Play();
                        }
                    } else if (ev->type == MFP_EVENT_TYPE_PLAYBACK_ENDED) {
                        if (studioVideoReady_ && !studioSeekPending_ && GetTickCount64() >= studioIgnoreEndUntilMs_) {
                            int curIdx = studioLoadedClipIdx_;
                            if (curIdx < 0 || curIdx >= static_cast<int>(studioClips_.size())) {
                                double tmpL = 0.0, tmpC = 0.0;
                                MapTimelineToClip(studioPlayheadSec_, curIdx, tmpL, tmpC);
                            }
                            if (studioPlaying_ && curIdx >= 0) {
                                AdvancePastStudioClip(curIdx);
                            } else {
                                studioPlaying_ = false;
                                studioGapLastTickMs_ = 0;
                                studioPlayheadSec_ = StudioTotalDuration();
                                if (studioMicPlayer_) studioMicPlayer_->Pause();
                                if (studioOverlayPlayer_) studioOverlayPlayer_->Pause();
                                if (studioMusicPlayer_) studioMusicPlayer_->Pause();
                                SyncStudioFxOverlay();
                                studioLayerValid_ = false;
                studioPlayheadFastTick_ = false;
                if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
                            }
                        }
                    }
                } else if (ev->role == 1 && studioMusicPlayer_) {
                    if (ev->type == MFP_EVENT_TYPE_MEDIAITEM_SET) {
                        studioAudioReady_ = true;
                        studioMusicPlayer_->SetMute(FALSE);
                        for (const auto& m : studioMusic_) {
                            if (_wcsicmp(m.path.c_str(), studioLoadedMusicPath_.c_str()) == 0) {
                                float musVol = std::max(0.0f, std::min(1.0f, static_cast<float>(m.volPct) / 100.0f));
                                studioMusicPlayer_->SetVolume(musVol);
                                studioAppliedMusVol_ = musVol;
                                break;
                            }
                        }
                        if (studioPendingAudioSeekSec_ >= 0.0) {
                            PROPVARIANT ap;
                            PropVariantInit(&ap);
                            ap.vt = VT_I8;
                            ap.hVal.QuadPart = static_cast<LONGLONG>(studioPendingAudioSeekSec_ * 1e7);
                            studioMusicPlayer_->SetPosition(MFP_POSITIONTYPE_100NS, &ap);
                            PropVariantClear(&ap);
                            studioPendingAudioSeekSec_ = -1.0;
                        }
                        if (studioPlaying_) studioMusicPlayer_->Play();
                        else studioMusicPlayer_->Pause();
                    }
                } else if (ev->role == 2 && studioMicPlayer_) {
                    if (ev->type == MFP_EVENT_TYPE_MEDIAITEM_SET) {
                        studioMicReady_ = true;
                        studioMicSeekPending_ = false;
                        studioMicRatePending_ = false;
                        int idx = studioLoadedClipIdx_;
                        if (idx >= 0 && idx < static_cast<int>(studioClips_.size())) {
                            const auto& c = studioClips_[static_cast<size_t>(idx)];
                            float gVol = 1.0f, mVol = 0.0f;
                            bool gMute = false, mMute = true, splitMic = false;
                            ComputeClipPreviewAudio(c, gVol, gMute, mVol, mMute, splitMic);
                            studioMicPlayer_->SetVolume(mVol);
                            studioMicPlayer_->SetMute(mMute ? TRUE : FALSE);
                            studioAppliedMicVol_ = mVol;
                            studioAppliedMicMute_ = mMute ? 1 : 0;
                            studioAppliedMicRate_ = -1.0f;
                            ApplyPlayerRateSafe(studioMicPlayer_, static_cast<float>(c.speed), studioAppliedMicRate_, &studioMicRatePending_);
                        }
                        if (studioPendingMicSeekSec_ >= 0.0) {
                            PROPVARIANT mp;
                            PropVariantInit(&mp);
                            mp.vt = VT_I8;
                            mp.hVal.QuadPart = static_cast<LONGLONG>(studioPendingMicSeekSec_ * 1e7);
                            studioMicSeekPending_ = SUCCEEDED(studioMicPlayer_->SetPosition(MFP_POSITIONTYPE_100NS, &mp));
                            studioMicNextSeekMs_ = GetTickCount64() + 700;
                            PropVariantClear(&mp);
                            studioPendingMicSeekSec_ = -1.0;
                        }
                        if (studioPlaying_ && !studioMicRatePending_) studioMicPlayer_->Play();
                        else if (!studioPlaying_) studioMicPlayer_->Pause();
                    } else if (ev->type == MFP_EVENT_TYPE_POSITION_SET) {
                        studioMicSeekPending_ = false;
                    } else if (ev->type == MFP_EVENT_TYPE_RATE_SET) {
                        if (studioMicRatePending_) {
                            studioMicRatePending_ = false;
                            if (studioPlaying_) studioMicPlayer_->Play();
                        }
                    }
                } else if (ev->role == 3 && studioOverlayPlayer_) {
                    if (ev->type == MFP_EVENT_TYPE_MEDIAITEM_SET) {
                        studioOverlayReady_ = true;
                        studioOverlayRatePending_ = false;
                        int idx = studioLoadedOverlayIdx_;
                        if (idx >= 0 && idx < static_cast<int>(studioOverlayClips_.size())) {
                            const auto& ov = studioOverlayClips_[static_cast<size_t>(idx)];
                            float vol = std::max(0.0f, std::min(1.0f,
                                static_cast<float>(ov.hasMultiTrack ? std::max(ov.gameVolPct, ov.micVolPct) : ov.gameVolPct) / 100.0f));
                            bool mute = (ov.gameVolPct <= 0 && (!ov.hasMultiTrack || ov.micVolPct <= 0));
                            studioOverlayPlayer_->SetVolume(vol);
                            studioOverlayPlayer_->SetMute(mute ? TRUE : FALSE);
                            studioAppliedOverlayVol_ = vol;
                            studioAppliedOverlayMute_ = mute ? 1 : 0;
                            studioAppliedOverlayRate_ = -1.0f;
                            ApplyPlayerRateSafe(studioOverlayPlayer_, static_cast<float>(ov.speed), studioAppliedOverlayRate_, &studioOverlayRatePending_);
                        }
                        if (studioPendingOverlaySeekSec_ > 0.01) {
                            PROPVARIANT op;
                            PropVariantInit(&op);
                            op.vt = VT_I8;
                            op.hVal.QuadPart = static_cast<LONGLONG>(studioPendingOverlaySeekSec_ * 1e7);
                            studioOverlaySeekPending_ = true;
                            studioOverlayNextSeekMs_ = GetTickCount64() + 700;
                            studioOverlayIgnoreEndUntilMs_ = GetTickCount64() + 500;
                            if (FAILED(studioOverlayPlayer_->SetPosition(MFP_POSITIONTYPE_100NS, &op))) {
                                studioOverlaySeekPending_ = false;
                            }
                            PropVariantClear(&op);
                        } else {
                            studioOverlaySeekPending_ = false;
                            studioOverlayIgnoreEndUntilMs_ = GetTickCount64() + 180;
                        }
                        studioPendingOverlaySeekSec_ = -1.0;
                        studioOverlayPlayer_->UpdateVideo();
                        if (studioPlaying_ && !studioOverlayRatePending_) studioOverlayPlayer_->Play();
                        else if (!studioPlaying_) studioOverlayPlayer_->Pause();
                    } else if (ev->type == MFP_EVENT_TYPE_POSITION_SET) {
                        studioOverlaySeekPending_ = false;
                        studioOverlayIgnoreEndUntilMs_ = GetTickCount64() + 120;
                        if (!studioPlaying_) studioOverlayPlayer_->UpdateVideo();
                    } else if (ev->type == MFP_EVENT_TYPE_RATE_SET) {
                        if (studioOverlayRatePending_) {
                            studioOverlayRatePending_ = false;
                            studioOverlayIgnoreEndUntilMs_ = GetTickCount64() + 180;
                            studioOverlayPlayer_->UpdateVideo();
                            if (studioPlaying_) studioOverlayPlayer_->Play();
                        }
                    } else if (ev->type == MFP_EVENT_TYPE_PLAYBACK_ENDED) {
                        if (studioOverlayReady_ && !studioOverlaySeekPending_ &&
                            GetTickCount64() >= studioOverlayIgnoreEndUntilMs_) {
                            studioOverlayPlayer_->Pause();
                        }
                    }
                }
            }
            delete ev;
        }
        outRes = 0;
        return true;
    }

    if (msg == ui::WM_MW_STUDIO_WAVE_READY) {
        auto* wm = reinterpret_cast<StudioWaveDoneMsg*>(lParam);
        if (wm) {
            if (wm->gen == studioGen_.load() && studioOpen_) {
                if (!wm->isMusic) {
                    for (auto& c : studioClips_) {
                        if (_wcsicmp(c.path.c_str(), wm->path.c_str()) == 0) {
                            c.wavePeaks = wm->peaks;
                            c.waveLoaded = true;
                        }
                    }
                    for (auto& c : studioOverlayClips_) {
                        if (_wcsicmp(c.path.c_str(), wm->path.c_str()) == 0) {
                            c.wavePeaks = wm->peaks;
                            c.waveLoaded = true;
                        }
                    }
                } else {
                    for (auto& m : studioMusic_) {
                        if (_wcsicmp(m.path.c_str(), wm->path.c_str()) == 0) {
                            m.wavePeaks = wm->peaks;
                            m.waveLoaded = true;
                        }
                    }
                }
                studioLayerValid_ = false;
                studioPlayheadFastTick_ = false;
                if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
            }
            delete wm;
        }
        outRes = 0;
        return true;
    }
    return false;
}

bool MainWindow::HandleStudioPreTranslate(const MSG& msg) {
    if (!studioOpen_ || activeTab_ != 1 || msg.message != WM_KEYDOWN) return false;
    UINT vk = static_cast<UINT>(msg.wParam);
    if (vk == VK_ESCAPE) {
        if (!trimBusy_) CloseStudio();
        return true;
    }
    if (trimBusy_) return false;
    if (vk == VK_SPACE) { StudioTogglePlayPause(); return true; }
    if (vk == VK_LEFT)  {
        double step = (GetKeyState(VK_SHIFT) & 0x8000) ? -0.2 : -1.0;
        StudioSeekTimeline(studioPlayheadSec_ + step);
        return true;
    }
    if (vk == VK_RIGHT) {
        double step = (GetKeyState(VK_SHIFT) & 0x8000) ? +0.2 : +1.0;
        StudioSeekTimeline(studioPlayheadSec_ + step);
        return true;
    }
    if (vk == 'S' || (vk == 'B' && (GetKeyState(VK_CONTROL) & 0x8000))) {
        studioLayerValid_ = false;
        studioPlayheadFastTick_ = false;
        StudioSplitAtPlayhead();
        return true;
    }
    if (vk == VK_OEM_4 || vk == 'I') {
        StudioTrimClipEdgeToPlayhead(true);
        return true;
    }
    if (vk == VK_OEM_6 || vk == 'O') {
        StudioTrimClipEdgeToPlayhead(false);
        return true;
    }
    if (vk == VK_DELETE) {
        StudioDeleteSelection();
        return true;
    }
    return false;
}

void MainWindow::PaintMontajLanding(void* gPtr, int cw, int ch) {
    auto& g = *reinterpret_cast<Gdiplus::Graphics*>(gPtr);
    Gdiplus::FontFamily ff(L"Segoe UI");
    Gdiplus::Font fTitle(&ff, 14.5f, Gdiplus::FontStyleBold, Gdiplus::UnitPoint);
    Gdiplus::Font fSub(&ff, 9.0f, Gdiplus::FontStyleRegular, Gdiplus::UnitPoint);
    Gdiplus::Font fBold(&ff, 9.8f, Gdiplus::FontStyleBold, Gdiplus::UnitPoint);
    Gdiplus::Font fSmall(&ff, 8.3f, Gdiplus::FontStyleRegular, Gdiplus::UnitPoint);

    Gdiplus::SolidBrush brText(Gc(238, 242, 248));
    Gdiplus::SolidBrush brMuted(Gc(148, 160, 180));
    Gdiplus::SolidBrush brBlueTxt(Gc(147, 197, 253));
    Gdiplus::SolidBrush brCyanTxt(Gc(103, 232, 249));
    Gdiplus::StringFormat sfLeft, sfCenter;
    sfLeft.SetAlignment(Gdiplus::StringAlignmentNear);
    sfLeft.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    sfLeft.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    sfLeft.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    sfCenter.SetAlignment(Gdiplus::StringAlignmentCenter);
    sfCenter.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    sfCenter.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);

    auto addBtnPx = [&](int id, int px, int py, int pw, int ph, const std::wstring& label,
                        Gdiplus::Color baseCol, Gdiplus::Color hoverCol, Gdiplus::Color borderCol, bool enabled = true) {
        RECT rc{ px, py, px + pw, py + ph };
        customButtons_.push_back({ id, rc, enabled });
        bool hov = enabled && (hoverBtnId_ == id);
        bool prs = enabled && (pressedBtnId_ == id);
        Gdiplus::Color fill = !enabled ? Gc(26, 31, 42) : (prs ? hoverCol : (hov ? hoverCol : baseCol));
        if (enabled && !prs) {
            Gdiplus::Color topC(fill.GetA(),
                static_cast<uint8_t>(std::min(255, fill.GetR() + 14)),
                static_cast<uint8_t>(std::min(255, fill.GetG() + 14)),
                static_cast<uint8_t>(std::min(255, fill.GetB() + 16)));
            FillRoundRectGrad(g, (float)rc.left, (float)rc.top, (float)pw, (float)ph, (float)S(9), topC, fill);
        } else {
            FillRoundRect(g, (float)rc.left, (float)rc.top, (float)pw, (float)ph, (float)S(9), fill);
        }
        if (borderCol.GetA() > 0) StrokeRoundRect(g, (float)rc.left, (float)rc.top, (float)pw, (float)ph, (float)S(9), borderCol);
        Gdiplus::SolidBrush tb(!enabled ? Gc(100, 112, 132) : Gc(245, 248, 255));
        g.DrawString(label.c_str(), -1, &fBold, Gdiplus::RectF((float)rc.left, (float)rc.top, (float)pw, (float)ph), &sfCenter, &tb);
    };

    const int bodyW = std::max(S(640), cw - S(264));
    g.DrawString(L"Montaj & Stüdyo", -1, &fTitle,
        Gdiplus::RectF((float)S(242), (float)S(14), (float)S(320), (float)S(28)), &sfLeft, &brText);
    g.DrawString(L"Kliplerinizi birleştirin, zaman çizelgesinde MP3 müzik ekleyin, oyun & mikrofon seslerini miksleyin.", -1, &fSmall,
        Gdiplus::RectF((float)S(242), (float)S(42), (float)bodyW, (float)S(18)), &sfLeft, &brMuted);

    // Hero card to open full Medal-style Studio page
    const int heroY = S(68), heroH = S(104);
    FillRoundRectGrad(g, (float)S(242), (float)heroY, (float)bodyW, (float)heroH, (float)S(14),
        Gc(22, 30, 52), Gc(15, 20, 34));
    StrokeRoundRect(g, (float)S(242), (float)heroY, (float)bodyW, (float)heroH, (float)S(14), Gc(99, 102, 241, 135), 1.3f);
    FillRoundRect(g, (float)S(258), (float)(heroY + S(16)), (float)S(66), (float)S(20), (float)S(10), Gc(124, 58, 237, 190));
    g.DrawString(L"STÜDYO", -1, &fSmall,
        Gdiplus::RectF((float)S(258), (float)(heroY + S(16)), (float)S(66), (float)S(20)), &sfCenter, &brText);
    g.DrawString(L"Çok Kanallı Zaman Çizelgesi Düzenleyici", -1, &fTitle,
        Gdiplus::RectF((float)S(332), (float)(heroY + S(13)), (float)std::max(S(260), bodyW - S(340)), (float)S(26)), &sfLeft, &brText);
    g.DrawString(L"Soldan klip seçin  •  Alt kanaldan sesleri ayarlayın  •  İstediğiniz saniyeye MP3 müzik koyun", -1, &fSub,
        Gdiplus::RectF((float)S(258), (float)(heroY + S(46)), (float)std::max(S(300), bodyW - S(270)), (float)S(22)), &sfLeft, &brCyanTxt);
    g.DrawString(L"Böl / Kes  •  Süre Kırpma  •  Hız (0.5x-2x)  •  Karartma Geçişi  •  9:16 Dikey  •  Discord ≤10/20 MB", -1, &fSmall,
        Gdiplus::RectF((float)S(258), (float)(heroY + S(70)), (float)std::max(S(300), bodyW - S(270)), (float)S(20)), &sfLeft, &brMuted);

    addBtnPx(ui::BTN_MNT_OPEN_STUDIO, S(242) + bodyW - S(218), heroY + S(29), S(200), S(46),
        L"Düzenleyiciyi Aç  →", Gc(16, 185, 129), Gc(5, 150, 105), Gc(52, 211, 153), !trimBusy_);

    // Quick clip selector + pre-queue below
    const int colGap = S(16);
    const int leftW = (bodyW - colGap) / 2;
    const int rightX = S(242) + leftW + colGap;
    const int rightW = bodyW - leftW - colGap;
    const int listTop = heroY + heroH + S(14);
    const int listH = std::max(S(180), ch - listTop - S(24));

    FillRoundRect(g, (float)S(242), (float)listTop, (float)leftW, (float)listH, (float)S(12), Gc(16, 21, 33));
    StrokeRoundRect(g, (float)S(242), (float)listTop, (float)leftW, (float)listH, (float)S(12), Gc(44, 56, 80));
    g.DrawString(L"Kliplerim (Hızlı Seçim)", -1, &fBold,
        Gdiplus::RectF((float)S(256), (float)(listTop + S(10)), (float)(leftW - S(28)), (float)S(22)), &sfLeft, &brBlueTxt);

    const int rowH = S(40);
    const int rowStartY = listTop + S(38);
    const int maxVisLib = std::max(1, (listH - S(46)) / rowH);
    const int maxLibSc = std::max(0, static_cast<int>(clips_.size()) - maxVisLib);
    montageLibScroll_ = std::max(0, std::min(montageLibScroll_, maxLibSc));

    for (int vi = 0; vi < maxVisLib; ++vi) {
        int ci = montageLibScroll_ + vi;
        if (ci >= static_cast<int>(clips_.size())) break;
        const auto& c = clips_[static_cast<size_t>(ci)];
        int ry = rowStartY + vi * rowH;
        FillRoundRect(g, (float)S(252), (float)ry, (float)(leftW - S(20)), (float)(rowH - S(5)), (float)S(8), Gc(22, 29, 45));
        wchar_t meta[64] = {};
        swprintf(meta, 64, L"%.1f sn • %.1f MB", c.durationSeconds, static_cast<double>(c.fileSizeBytes) / (1024.0 * 1024.0));
        g.DrawString(c.fileName.c_str(), -1, &fSmall,
            Gdiplus::RectF((float)S(260), (float)(ry + S(3)), (float)(leftW - S(94)), (float)S(16)), &sfLeft, &brText);
        g.DrawString(meta, -1, &fSmall,
            Gdiplus::RectF((float)S(260), (float)(ry + S(18)), (float)(leftW - S(94)), (float)S(14)), &sfLeft, &brMuted);
        addBtnPx(ui::BTN_MNT_ADD_BASE + ci, S(242) + leftW - S(72), ry + S(5), S(54), S(25), L"+ Ekle",
            Gc(37, 99, 235), Gc(59, 130, 246), Gc(96, 165, 250), !trimBusy_ && ci < 900);
    }

    FillRoundRect(g, (float)rightX, (float)listTop, (float)rightW, (float)listH, (float)S(12), Gc(16, 21, 33));
    StrokeRoundRect(g, (float)rightX, (float)listTop, (float)rightW, (float)listH, (float)S(12), Gc(59, 130, 246, 110));
    wchar_t qHdr[96] = {};
    swprintf(qHdr, 96, L"Hazırlanan Sıra (%zu klip)", montagePaths_.size());
    g.DrawString(qHdr, -1, &fBold,
        Gdiplus::RectF((float)(rightX + S(14)), (float)(listTop + S(10)), (float)(rightW - S(100)), (float)S(22)), &sfLeft, &brBlueTxt);
    addBtnPx(ui::BTN_MNT_CLEAR, rightX + rightW - S(78), listTop + S(8), S(64), S(24), L"Temizle",
        Gc(45, 55, 75), Gc(65, 80, 108), Gc(90, 110, 140), !trimBusy_ && !montagePaths_.empty());

    if (montagePaths_.empty()) {
        g.DrawString(L"Doğrudan 'Düzenleyiciyi Aç'a basabilir veya soldan klip sırası seçebilirsiniz.", -1, &fSmall,
            Gdiplus::RectF((float)(rightX + S(16)), (float)(listTop + S(52)), (float)(rightW - S(32)), (float)S(24)), &sfLeft, &brMuted);
    } else {
        const int maxVisQ = std::max(1, (listH - S(46)) / rowH);
        const int maxQSc = std::max(0, static_cast<int>(montagePaths_.size()) - maxVisQ);
        montageQueueScroll_ = std::max(0, std::min(montageQueueScroll_, maxQSc));
        for (int vi = 0; vi < maxVisQ; ++vi) {
            int qi = montageQueueScroll_ + vi;
            if (qi >= static_cast<int>(montagePaths_.size())) break;
            const std::wstring& qp = montagePaths_[static_cast<size_t>(qi)];
            size_t sl = qp.find_last_of(L"\\/");
            std::wstring qName = (sl != std::wstring::npos) ? qp.substr(sl + 1) : qp;
            int ry = rowStartY + vi * rowH;
            FillRoundRect(g, (float)(rightX + S(10)), (float)ry, (float)(rightW - S(20)), (float)(rowH - S(5)), (float)S(8), Gc(22, 29, 45));
            wchar_t qLine[256] = {};
            swprintf(qLine, 256, L"#%d  %ls", qi + 1, qName.c_str());
            g.DrawString(qLine, -1, &fSmall,
                Gdiplus::RectF((float)(rightX + S(18)), (float)(ry + S(8)), (float)(rightW - S(124)), (float)S(18)), &sfLeft, &brText);
            int bx = rightX + rightW - S(104);
            addBtnPx(ui::BTN_MNT_UP_BASE + qi, bx, ry + S(5), S(26), S(25), L"↑",
                Gc(34, 42, 58), Gc(50, 62, 86), Gc(70, 86, 116), !trimBusy_ && qi > 0);
            addBtnPx(ui::BTN_MNT_DOWN_BASE + qi, bx + S(30), ry + S(5), S(26), S(25), L"↓",
                Gc(34, 42, 58), Gc(50, 62, 86), Gc(70, 86, 116), !trimBusy_ && (qi + 1 < static_cast<int>(montagePaths_.size())));
            addBtnPx(ui::BTN_MNT_DEL_BASE + qi, bx + S(60), ry + S(5), S(26), S(25), L"×",
                Gc(127, 29, 29), Gc(185, 28, 28), Gc(220, 38, 38), !trimBusy_);
        }
    }
    if (!footerMsg_.empty()) {
        const bool isErr = (footerMsg_.find(L"başarısız") != std::wstring::npos ||
                            footerMsg_.find(L"Hata") != std::wstring::npos ||
                            footerMsg_.find(L"olmalı") != std::wstring::npos);
        Gdiplus::SolidBrush brMsg(isErr ? Gc(252, 165, 165) : Gc(103, 232, 249));
        g.DrawString(footerMsg_.c_str(), -1, &fSmall,
            Gdiplus::RectF((float)S(246), (float)(ch - S(22)), (float)std::max(S(160), bodyW - S(8)), (float)S(20)),
            &sfLeft, &brMsg);
    }
}

void MainWindow::PaintStudio(HDC dstDc, int cw, int ch) {
    if (!dstDc || cw <= 0 || ch <= 0) return;

    const StudioGeometry gm = CalcStudioGeom(cw, ch, static_cast<int>(dpi_));
    const double totalDur = StudioTotalDuration();

    auto drawPlayheadOverlay = [&](HDC targetDc) {
        const int bx = gm.leftW + S(10);
        const int by = gm.toolY + S(5);
        const int tx = std::max(bx + S(320), (gm.leftW + cw) / 2 - S(72));
        std::wstring timeDisp = FormatSecTenths(studioPlayheadSec_) + L" / " + FormatSecTenths(totalDur);

        // Pure Win32 GDI overlay (zero Gdiplus surface readback / stall at 60Hz)
        HFONT timeFont = CreateFontW(-MulDiv(11, static_cast<int>(dpi_), 96), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        HGDIOBJ oldFont = timeFont ? SelectObject(targetDc, timeFont) : nullptr;
        int prevBk = SetBkMode(targetDc, TRANSPARENT);
        COLORREF prevCol = SetTextColor(targetDc, RGB(238, 242, 248));
        RECT txtRc{ tx + S(72), by, tx + S(174), by + S(26) };
        DrawTextW(targetDc, timeDisp.c_str(), -1, &txtRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SetTextColor(targetDc, prevCol);
        SetBkMode(targetDc, prevBk);
        if (oldFont) SelectObject(targetDc, oldFont);
        if (timeFont) DeleteObject(timeFont);

        const double mScroll = std::max(0.0, totalDur + 4.0 - (gm.tlViewRc.right - gm.tlViewRc.left) / studioPxPerSec_);
        const double clampedScroll = std::max(0.0, std::min(studioTimelineScrollSec_, mScroll));
        int pxHead = static_cast<int>(std::lround(gm.tlViewRc.left + (studioPlayheadSec_ - clampedScroll) * studioPxPerSec_));
        if (pxHead >= gm.tlViewRc.left - 2 && pxHead <= gm.tlViewRc.right + 8) {
            int saved = SaveDC(targetDc);
            IntersectClipRect(targetDc, gm.hdrW + 1, gm.timelineTop, cw - 1, ch);
            HPEN pHalo = CreatePen(PS_SOLID, 5, RGB(28, 78, 120));
            HGDIOBJ oldPen = SelectObject(targetDc, pHalo);
            MoveToEx(targetDc, pxHead, gm.timelineTop + S(12), nullptr);
            LineTo(targetDc, pxHead, ch);
            HPEN pLine = CreatePen(PS_SOLID, 2, RGB(56, 189, 248));
            SelectObject(targetDc, pLine);
            MoveToEx(targetDc, pxHead, gm.timelineTop + S(12), nullptr);
            LineTo(targetDc, pxHead, ch);
            SelectObject(targetDc, oldPen);
            DeleteObject(pHalo);
            DeleteObject(pLine);
            RestoreDC(targetDc, saved);

            HPEN capPen = CreatePen(PS_SOLID, 1, RGB(224, 242, 254));
            HBRUSH capBr = CreateSolidBrush(RGB(56, 152, 242));
            HGDIOBJ oP = SelectObject(targetDc, capPen);
            HGDIOBJ oB = SelectObject(targetDc, capBr);
            RoundRect(targetDc, pxHead - S(6), gm.timelineTop + S(2), pxHead + S(6), gm.timelineTop + S(16), S(6), S(6));
            SelectObject(targetDc, oB);
            SelectObject(targetDc, oP);
            DeleteObject(capBr);
            DeleteObject(capPen);
        }
    };

    if (studioLayerValid_ && studioLayerDc_ && studioLayerW_ == cw && studioLayerH_ == ch) {
        BitBlt(dstDc, 0, 0, cw, ch, studioLayerDc_, 0, 0, SRCCOPY);
        customButtons_ = studioLayerButtons_;
        drawPlayheadOverlay(dstDc);
        return;
    }

    if (!studioLayerDc_ || studioLayerW_ != cw || studioLayerH_ != ch) {
        if (studioLayerDc_) {
            if (studioLayerOld_) SelectObject(studioLayerDc_, studioLayerOld_);
            if (studioLayerBmp_) DeleteObject(studioLayerBmp_);
            DeleteDC(studioLayerDc_);
        }
        studioLayerDc_ = CreateCompatibleDC(dstDc);
        BITMAPINFO sbmi{};
        sbmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        sbmi.bmiHeader.biWidth = cw;
        sbmi.bmiHeader.biHeight = -ch;
        sbmi.bmiHeader.biPlanes = 1;
        sbmi.bmiHeader.biBitCount = 32;
        sbmi.bmiHeader.biCompression = BI_RGB;
        void* sBits = nullptr;
        studioLayerBmp_ = CreateDIBSection(dstDc, &sbmi, DIB_RGB_COLORS, &sBits, nullptr, 0);
        if (!studioLayerBmp_) studioLayerBmp_ = CreateCompatibleBitmap(dstDc, cw, ch);
        studioLayerOld_ = SelectObject(studioLayerDc_, studioLayerBmp_);
        studioLayerW_ = cw;
        studioLayerH_ = ch;
    }

    auto getMiniThumb = [&](const std::wstring& path) -> HBITMAP {
        auto mIt = studioMiniThumbs_.find(path);
        if (mIt != studioMiniThumbs_.end()) return mIt->second;
        auto it = thumbBmps_.find(path);
        if (it == thumbBmps_.end() || !it->second) return nullptr;
        BITMAP bm{};
        if (!GetObjectW(it->second, sizeof(bm), &bm) || bm.bmWidth <= 0 || bm.bmHeight <= 0) return nullptr;
        const int tw = 128, th = 72;
        HDC srcDc = CreateCompatibleDC(dstDc);
        HDC tmpDc = CreateCompatibleDC(dstDc);
        HBITMAP smallBmp = CreateCompatibleBitmap(dstDc, tw, th);
        HGDIOBJ o1 = SelectObject(srcDc, it->second);
        HGDIOBJ o2 = SelectObject(tmpDc, smallBmp);
        SetStretchBltMode(tmpDc, HALFTONE);
        SetBrushOrgEx(tmpDc, 0, 0, nullptr);
        StretchBlt(tmpDc, 0, 0, tw, th, srcDc, 0, 0, bm.bmWidth, bm.bmHeight, SRCCOPY);
        SelectObject(srcDc, o1);
        SelectObject(tmpDc, o2);
        DeleteDC(srcDc);
        DeleteDC(tmpDc);
        studioMiniThumbs_[path] = smallBmp;
        return smallBmp;
    };

    {
    Gdiplus::Graphics g(studioLayerDc_);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    customButtons_.clear();

    Gdiplus::FontFamily ff(L"Segoe UI");
    Gdiplus::Font fTitle(&ff, 11.5f, Gdiplus::FontStyleBold, Gdiplus::UnitPoint);
    Gdiplus::Font fBold(&ff, 9.2f, Gdiplus::FontStyleBold, Gdiplus::UnitPoint);
    Gdiplus::Font fSmall(&ff, 8.2f, Gdiplus::FontStyleRegular, Gdiplus::UnitPoint);
    Gdiplus::Font fTiny(&ff, 7.6f, Gdiplus::FontStyleBold, Gdiplus::UnitPoint);

    Gdiplus::SolidBrush brText(Gc(238, 242, 248));
    Gdiplus::SolidBrush brMuted(Gc(148, 160, 180));
    Gdiplus::SolidBrush brCyan(Gc(103, 232, 249));
    Gdiplus::SolidBrush brPurple(Gc(216, 180, 254));
    Gdiplus::StringFormat sfLeft, sfCenter, sfRight;
    sfLeft.SetAlignment(Gdiplus::StringAlignmentNear);
    sfLeft.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    sfLeft.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    sfLeft.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    sfCenter.SetAlignment(Gdiplus::StringAlignmentCenter);
    sfCenter.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    sfCenter.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    sfRight.SetAlignment(Gdiplus::StringAlignmentFar);
    sfRight.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    sfRight.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);

    auto addBtnPx = [&](int id, int px, int py, int pw, int ph, const std::wstring& label,
                        Gdiplus::Color baseCol, Gdiplus::Color hoverCol, Gdiplus::Color borderCol,
                        bool enabled = true, bool smallFont = false) {
        RECT rc{ px, py, px + pw, py + ph };
        customButtons_.push_back({ id, rc, enabled });
        bool hov = enabled && (hoverBtnId_ == id);
        bool prs = enabled && (pressedBtnId_ == id);
        Gdiplus::Color fill = !enabled ? Gc(24, 29, 40) : (prs ? hoverCol : (hov ? hoverCol : baseCol));
        if (enabled && !prs) {
            Gdiplus::Color topC(fill.GetA(),
                static_cast<uint8_t>(std::min(255, fill.GetR() + 14)),
                static_cast<uint8_t>(std::min(255, fill.GetG() + 14)),
                static_cast<uint8_t>(std::min(255, fill.GetB() + 16)));
            FillRoundRectGrad(g, (float)rc.left, (float)rc.top, (float)pw, (float)ph, (float)S(8), topC, fill);
        } else {
            FillRoundRect(g, (float)rc.left, (float)rc.top, (float)pw, (float)ph, (float)S(8), fill);
        }
        if (borderCol.GetA() > 0) StrokeRoundRect(g, (float)rc.left, (float)rc.top, (float)pw, (float)ph, (float)S(8), borderCol);
        Gdiplus::SolidBrush tb(!enabled ? Gc(96, 108, 128) : Gc(244, 247, 255));
        g.DrawString(label.c_str(), -1, smallFont ? &fSmall : &fBold,
            Gdiplus::RectF((float)rc.left, (float)rc.top, (float)pw, (float)ph), &sfCenter, &tb);
    };

    // Base dark Anlık Klip backdrop + subtle signature blue/violet ambient glow orbs
    g.Clear(Gc(9, 12, 19));
    {
        Gdiplus::GraphicsPath gp1;
        gp1.AddEllipse(S(140), -S(90), S(480), S(280));
        Gdiplus::PathGradientBrush pgb1(&gp1);
        pgb1.SetCenterColor(Gc(37, 99, 235, 34));
        Gdiplus::Color s1[1] = { Gc(37, 99, 235, 0) };
        int c1 = 1;
        pgb1.SetSurroundColors(s1, &c1);
        g.FillPath(&pgb1, &gp1);

        Gdiplus::GraphicsPath gp2;
        gp2.AddEllipse(cw - S(360), -S(80), S(440), S(260));
        Gdiplus::PathGradientBrush pgb2(&gp2);
        pgb2.SetCenterColor(Gc(139, 92, 246, 30));
        Gdiplus::Color s2[1] = { Gc(139, 92, 246, 0) };
        int c2 = 1;
        pgb2.SetSurroundColors(s2, &c2);
        g.FillPath(&pgb2, &gp2);
    }

    // ================= 1. TOP BAR (Anlık Klip Stüdyo Signature Header) =================
    {
        Gdiplus::LinearGradientBrush brTopGrad(
            Gdiplus::PointF(0, 0), Gdiplus::PointF(0, (float)gm.topH),
            Gc(19, 25, 40), Gc(12, 16, 26));
        g.FillRectangle(&brTopGrad, 0, 0, cw, gm.topH);
        Gdiplus::Pen pSep(Gc(46, 58, 86), 1.0f);
        g.DrawLine(&pSep, 0, gm.topH, cw, gm.topH);

        // Anlık Klip lens emblem (matching main sidebar & desktop icon DNA)
        FillRoundRectGrad(g, (float)S(12), (float)S(10), (float)S(28), (float)S(28), (float)S(8),
            Gc(59, 130, 246), Gc(124, 58, 237));
        {
            Gdiplus::SolidBrush brWhite(Gc(255, 255, 255));
            g.FillEllipse(&brWhite, (float)S(19), (float)S(17), (float)S(14), (float)S(14));
            Gdiplus::SolidBrush brCore(app_.IsRunning() ? Gc(239, 68, 68) : Gc(100, 116, 139));
            g.FillEllipse(&brCore, (float)S(22), (float)S(20), (float)S(8), (float)S(8));
        }

        g.DrawString(L"Anlık Klip", -1, &fTitle,
            Gdiplus::RectF((float)S(46), (float)S(7), (float)S(96), (float)S(34)), &sfLeft, &brText);
        FillRoundRectGrad(g, (float)S(142), (float)S(14), (float)S(60), (float)S(20), (float)S(10),
            Gc(37, 99, 235, 95), Gc(124, 58, 237, 95));
        StrokeRoundRect(g, (float)S(142), (float)S(14), (float)S(60), (float)S(20), (float)S(10), Gc(139, 92, 246, 175));
        g.DrawString(L"STÜDYO", -1, &fTiny,
            Gdiplus::RectF((float)S(142), (float)S(14), (float)S(60), (float)S(20)), &sfCenter, &brPurple);

        wchar_t statsTxt[64] = {};
        swprintf(statsTxt, 64, L"%zu klip • %.1f sn", studioClips_.size(), totalDur);
        FillRoundRect(g, (float)S(210), (float)S(12), (float)S(112), (float)S(24), (float)S(12), Gc(20, 27, 42));
        StrokeRoundRect(g, (float)S(210), (float)S(12), (float)S(112), (float)S(24), (float)S(12), Gc(56, 189, 248, 85));
        g.DrawString(statsTxt, -1, &fSmall,
            Gdiplus::RectF((float)S(210), (float)S(12), (float)S(112), (float)S(24)), &sfCenter, &brCyan);

        int midX = std::max(S(332), (cw - S(390)) / 2 + S(26));
        addBtnPx(ui::BTN_STU_ASPECT, midX, S(9), S(104), S(30),
            studioVertical916_ ? L"9:16 Dikey" : L"16:9 Yatay",
            studioVertical916_ ? Gc(109, 40, 217) : Gc(24, 31, 48),
            studioVertical916_ ? Gc(124, 58, 237) : Gc(36, 46, 70),
            studioVertical916_ ? Gc(167, 139, 250) : Gc(54, 70, 102), !trimBusy_, true);
        addBtnPx(ui::BTN_STU_FADE, midX + S(110), S(9), S(124), S(30),
            studioFade_ ? L"Geçiş: Karartma" : L"Geçiş: Keskin",
            studioFade_ ? Gc(30, 64, 175) : Gc(24, 31, 48),
            studioFade_ ? Gc(37, 99, 235) : Gc(36, 46, 70),
            studioFade_ ? Gc(96, 165, 250) : Gc(54, 70, 102), !trimBusy_, true);

        const wchar_t* tgtLbl = (studioTargetMb_ == 10) ? L"Discord ≤10 MB"
                              : (studioTargetMb_ == 20 ? L"Discord ≤20 MB" : L"Tam Kalite");
        addBtnPx(ui::BTN_STU_TARGET, midX + S(240), S(9), S(122), S(30), tgtLbl,
            studioTargetMb_ > 0 ? Gc(79, 70, 229) : Gc(24, 31, 48),
            studioTargetMb_ > 0 ? Gc(99, 102, 241) : Gc(36, 46, 70),
            studioTargetMb_ > 0 ? Gc(165, 180, 252) : Gc(54, 70, 102), !trimBusy_, true);

        if (trimBusy_) {
            addBtnPx(ui::BTN_STU_CANCEL, cw - S(120), S(9), S(104), S(30), L"İptal Et",
                Gc(153, 27, 27), Gc(185, 28, 28), Gc(248, 113, 113), true);
        } else {
            addBtnPx(ui::BTN_STU_EXIT, cw - S(236), S(9), S(84), S(30), L"← Çıkış",
                Gc(24, 31, 48), Gc(40, 50, 76), Gc(64, 78, 108), true, true);
            addBtnPx(ui::BTN_STU_RENDER, cw - S(144), S(9), S(130), S(30), L"Montajı Oluştur",
                Gc(16, 185, 129), Gc(5, 150, 105), Gc(110, 231, 183), !studioClips_.empty() || !studioOverlayClips_.empty(), true);
        }
    }

    // ================= 2. FAR-LEFT LIBRARY & MUSIC DRAWER =================
    {
        Gdiplus::LinearGradientBrush brLeftGrad(
            Gdiplus::PointF(0, (float)gm.topH), Gdiplus::PointF(0, (float)gm.timelineTop),
            Gc(16, 21, 34), Gc(11, 15, 24));
        g.FillRectangle(&brLeftGrad, 0, gm.topH + 1, gm.leftW, gm.timelineTop - gm.topH - 1);
        Gdiplus::Pen pSep(Gc(42, 54, 80), 1.0f);
        g.DrawLine(&pSep, gm.leftW, gm.topH, gm.leftW, gm.timelineTop);

        int tabGap = S(4);
        int tabW = (gm.leftW - S(20) - tabGap * 2) / 3;
        addBtnPx(ui::BTN_STU_LEFT_CLIPS, S(10), gm.topH + S(10), tabW, S(30), L"Kliplerim",
            studioLeftTab_ == 0 ? Gc(37, 99, 235) : Gc(22, 28, 42),
            studioLeftTab_ == 0 ? Gc(59, 130, 246) : Gc(34, 43, 64),
            studioLeftTab_ == 0 ? Gc(96, 165, 250) : Gc(48, 60, 86), true, true);
        addBtnPx(ui::BTN_STU_LEFT_MUSIC, S(10) + tabW + tabGap, gm.topH + S(10), tabW, S(30), L"Müzik",
            studioLeftTab_ == 1 ? Gc(124, 58, 237) : Gc(22, 28, 42),
            studioLeftTab_ == 1 ? Gc(139, 92, 246) : Gc(34, 43, 64),
            studioLeftTab_ == 1 ? Gc(196, 181, 253) : Gc(48, 60, 86), true, true);
        addBtnPx(ui::BTN_STU_LEFT_FX, S(10) + (tabW + tabGap) * 2, gm.topH + S(10), tabW, S(30), L"Geçişler",
            studioLeftTab_ == 2 ? Gc(14, 116, 144) : Gc(22, 28, 42),
            studioLeftTab_ == 2 ? Gc(6, 182, 212) : Gc(34, 43, 64),
            studioLeftTab_ == 2 ? Gc(103, 232, 249) : Gc(48, 60, 86), true, true);

        int bodyTop = gm.topH + S(48);
        int bodyH = std::max(S(80), gm.timelineTop - bodyTop - S(6));

        if (studioLeftTab_ == 0) {
            const int rowH = S(52);
            int maxVis = std::max(1, bodyH / rowH);
            int maxSc = std::max(0, static_cast<int>(clips_.size()) - maxVis);
            studioLibScroll_ = std::max(0, std::min(studioLibScroll_, maxSc));

            for (int vi = 0; vi < maxVis; ++vi) {
                int ci = studioLibScroll_ + vi;
                if (ci >= static_cast<int>(clips_.size())) break;
                const auto& c = clips_[static_cast<size_t>(ci)];
                int ry = bodyTop + vi * rowH;
                FillRoundRectGrad(g, (float)S(10), (float)ry, (float)(gm.leftW - S(20)), (float)(rowH - S(6)), (float)S(9),
                    Gc(24, 31, 48), Gc(18, 24, 38));
                StrokeRoundRect(g, (float)S(10), (float)ry, (float)(gm.leftW - S(20)), (float)(rowH - S(6)), (float)S(9), Gc(48, 62, 92));
                FillRoundRect(g, (float)S(10), (float)(ry + S(8)), (float)S(3), (float)(rowH - S(22)), 1.5f, Gc(56, 189, 248, 170));

                // Draw cached pre-scaled miniature thumbnail on far left of clip card
                RECT thRc{ S(16), ry + S(6), S(68), ry + rowH - S(12) };
                HBITMAP miniHbm = getMiniThumb(c.filePath);
                if (miniHbm) {
                    Gdiplus::Bitmap bmp(miniHbm, nullptr);
                    g.DrawImage(&bmp, static_cast<INT>(thRc.left), static_cast<INT>(thRc.top),
                        static_cast<INT>(thRc.right - thRc.left), static_cast<INT>(thRc.bottom - thRc.top));
                    StrokeRoundRect(g, (float)thRc.left, (float)thRc.top, (float)(thRc.right - thRc.left), (float)(thRc.bottom - thRc.top), 3.0f, Gc(70, 90, 128));
                } else {
                    FillRoundRect(g, (float)thRc.left, (float)thRc.top, (float)(thRc.right - thRc.left), (float)(thRc.bottom - thRc.top), (float)S(4), Gc(12, 16, 26));
                }

                std::wstring stem = BaseNameNoExt(c.fileName);
                g.DrawString(stem.c_str(), -1, &fSmall,
                    Gdiplus::RectF((float)S(72), (float)(ry + S(5)), (float)(gm.leftW - S(168)), (float)S(16)), &sfLeft, &brText);
                wchar_t sub[48] = {};
                swprintf(sub, 48, L"%.1f sn • %.0f MB", c.durationSeconds, static_cast<double>(c.fileSizeBytes) / (1024.0 * 1024.0));
                g.DrawString(sub, -1, &fTiny,
                    Gdiplus::RectF((float)S(72), (float)(ry + S(22)), (float)(gm.leftW - S(168)), (float)S(16)), &sfLeft, &brCyan);

                addBtnPx(ui::BTN_STU_ADD_CLIP_BASE + ci, gm.leftW - S(92), ry + S(10), S(40), S(26), L"+ V1",
                    Gc(37, 99, 235), Gc(59, 130, 246), Gc(96, 165, 250), !trimBusy_ && ci < 900, true);
                addBtnPx(ui::BTN_STU_ADD_OVR_BASE + ci, gm.leftW - S(49), ry + S(10), S(35), S(26), L"+ V2",
                    Gc(124, 58, 237), Gc(147, 51, 234), Gc(196, 181, 253), !trimBusy_ && ci < 900, true);
            }
        } else if (studioLeftTab_ == 1) {
            addBtnPx(ui::BTN_STU_PICK_MP3, S(12), bodyTop + S(2), gm.leftW - S(24), S(36), L"+ PC'den MP3 / Ses Ekle",
                Gc(124, 58, 237), Gc(139, 92, 246), Gc(196, 181, 253), !trimBusy_, true);
            g.DrawString(L"Eklediğiniz müziği alttaki M1\nşeridinde istediğiniz saniyeye\nsürükleyebilirsiniz.", -1, &fTiny,
                Gdiplus::RectF((float)S(12), (float)(bodyTop + S(44)), (float)(gm.leftW - S(24)), (float)S(44)), &sfLeft, &brMuted);

            int recTop = bodyTop + S(96);
            int recH = S(40);
            int maxRec = std::max(0, (bodyH - S(98)) / recH);
            for (int ri = 0; ri < maxRec && ri < static_cast<int>(studioRecentAudio_.size()); ++ri) {
                int ry = recTop + ri * recH;
                std::wstring name = BaseNameNoExt(studioRecentAudio_[static_cast<size_t>(ri)]);
                FillRoundRectGrad(g, (float)S(10), (float)ry, (float)(gm.leftW - S(20)), (float)(recH - S(6)), (float)S(8),
                    Gc(32, 24, 58), Gc(22, 18, 42));
                StrokeRoundRect(g, (float)S(10), (float)ry, (float)(gm.leftW - S(20)), (float)(recH - S(6)), (float)S(8), Gc(139, 92, 246, 130));
                g.DrawString(name.c_str(), -1, &fSmall,
                    Gdiplus::RectF((float)S(18), (float)ry, (float)(gm.leftW - S(90)), (float)(recH - S(6))), &sfLeft, &brPurple);
                addBtnPx(ui::BTN_STU_ADD_MUSIC_BASE + ri, gm.leftW - S(64), ry + S(4), S(48), S(26), L"+ Koy",
                    Gc(124, 58, 237), Gc(139, 92, 246), Gc(196, 181, 253), !trimBusy_ && ri < 500, true);
            }
        } else {
            g.DrawString(L"İmleci hedef saniyeye getirin,\n'+ Koy'a basın ve V1 üstünden\nsürükleyip istediğiniz yere koyun.", -1, &fTiny,
                Gdiplus::RectF((float)S(12), (float)(bodyTop + S(2)), (float)(gm.leftW - S(24)), (float)S(44)), &sfLeft, &brMuted);

            const int fxTop = bodyTop + S(52);
            const int fxRowH = S(52);
            for (int fi = 0; fi < kNumStudioFxPresets; ++fi) {
                const auto& fp = kStudioFxPresets[fi];
                int ry = fxTop + fi * fxRowH;
                if (ry + fxRowH - S(6) > gm.timelineTop - S(4)) break;
                FillRoundRectGrad(g, (float)S(10), (float)ry, (float)(gm.leftW - S(20)), (float)(fxRowH - S(6)), (float)S(9),
                    Gc(24, 31, 48), Gc(18, 24, 38));
                StrokeRoundRect(g, (float)S(10), (float)ry, (float)(gm.leftW - S(20)), (float)(fxRowH - S(6)), (float)S(9),
                    Gc(fp.r, fp.g, fp.b, 125));
                FillRoundRect(g, (float)S(16), (float)(ry + S(9)), (float)S(28), (float)S(28), (float)S(7),
                    Gc(fp.r, fp.g, fp.b, 48));
                StrokeRoundRect(g, (float)S(16), (float)(ry + S(9)), (float)S(28), (float)S(28), (float)S(7),
                    Gc(fp.r, fp.g, fp.b, 165));
                Gdiplus::SolidBrush brFxGlyph(Gc(fp.r, fp.g, fp.b));
                g.DrawString(fp.glyph, -1, &fBold,
                    Gdiplus::RectF((float)S(16), (float)(ry + S(9)), (float)S(28), (float)S(28)), &sfCenter, &brFxGlyph);
                g.DrawString(fp.title, -1, &fSmall,
                    Gdiplus::RectF((float)S(50), (float)(ry + S(5)), (float)(gm.leftW - S(116)), (float)S(16)), &sfLeft, &brText);
                g.DrawString(fp.desc, -1, &fTiny,
                    Gdiplus::RectF((float)S(50), (float)(ry + S(22)), (float)(gm.leftW - S(116)), (float)S(16)), &sfLeft, &brMuted);
                addBtnPx(ui::BTN_STU_ADD_FX_BASE + fi, gm.leftW - S(62), ry + S(10), S(46), S(26), L"+ Koy",
                    Gc(fp.r / 2, fp.g / 2, fp.b / 2), Gc(fp.r, fp.g, fp.b), Gc(fp.r, fp.g, fp.b), !trimBusy_, true);
            }
        }
    }

    // ================= 3. PREVIEW STAGE (Framed Anlık Klip Theater Canvas) =================
    {
        Gdiplus::LinearGradientBrush brStageGrad(
            Gdiplus::PointF((float)gm.leftW, (float)gm.topH),
            Gdiplus::PointF((float)cw, (float)gm.toolY),
            Gc(7, 10, 17), Gc(11, 15, 26));
        g.FillRectangle(&brStageGrad, gm.leftW + 1, gm.topH + 1, cw - gm.leftW - 1, gm.toolY - gm.topH - 1);

        const RECT canvasRc = CalcStageCanvasRect(gm, studioVertical916_, static_cast<int>(dpi_));
        const int vx = canvasRc.left, vy = canvasRc.top;
        const int vw = canvasRc.right - canvasRc.left, vh = canvasRc.bottom - canvasRc.top;

        int activeFrmIdx = -1;
        const MontageFrameSpec activeFrm = ResolveFrameAt(studioFrames_, studioPlayheadSec_, &activeFrmIdx);
        const RECT vSubRc = CalcVideoSubRect(canvasRc, activeFrm);

        const StudioTransitionItem* activeFx = nullptr;
        for (const auto& fx : studioTransitions_) {
            double halfW = std::max(0.15, fx.durationSec) * 0.5;
            if (studioPlayheadSec_ >= fx.timelineSec - halfW && studioPlayheadSec_ <= fx.timelineSec + halfW) {
                activeFx = &fx;
                break;
            }
        }

        // Full 100% export canvas outline (clearly shows black background when frame is shrunk)
        if (activeFrm.scale < 0.995 || studioDragMode_ == 12) {
            FillRoundRect(g, (float)vx, (float)vy, (float)vw, (float)vh, (float)S(8), Gc(3, 5, 10));
            Gdiplus::Pen pCanvas(Gc(71, 85, 105, 165), 1.0f);
            pCanvas.SetDashStyle(Gdiplus::DashStyleDash);
            g.DrawRectangle(&pCanvas, (float)vx, (float)vy, (float)vw, (float)vh);
        }

        // Ambient frame glow around active video sub-rectangle
        Gdiplus::Color stageGlowCol = (activeFrm.scale < 0.995 || studioDragMode_ == 12)
            ? Gc(245, 158, 11, 215)
            : (studioVertical916_ ? Gc(139, 92, 246, 165) : Gc(59, 130, 246, 145));
        float stageGlowW = (activeFrm.scale < 0.995 || studioDragMode_ == 12) ? 2.0f : 1.6f;
        if (activeFx) {
            const auto& ap = GetFxPreset(activeFx->type);
            stageGlowCol = Gc(ap.r, ap.g, ap.b, 235);
            stageGlowW = 2.6f;
        }
        StrokeRoundRect(g, (float)(vSubRc.left - 2), (float)(vSubRc.top - 2),
            (float)((vSubRc.right - vSubRc.left) + 4), (float)((vSubRc.bottom - vSubRc.top) + 4), (float)S(8),
            stageGlowCol, stageGlowW);

        if (trimBusy_) {
            int pw = S(380), ph = S(84);
            int px = gm.stageRc.left + (static_cast<int>(gm.stageRc.right - gm.stageRc.left) - pw) / 2;
            int py = gm.stageRc.top + (static_cast<int>(gm.stageRc.bottom - gm.stageRc.top) - ph) / 2;
            FillRoundRectGrad(g, (float)px, (float)py, (float)pw, (float)ph, (float)S(12), Gc(22, 30, 50), Gc(14, 19, 32));
            StrokeRoundRect(g, (float)px, (float)py, (float)pw, (float)ph, (float)S(12), Gc(52, 211, 153));
            g.DrawString(L"Anlık Klip Stüdyo render alıyor, lütfen bekleyin...", -1, &fBold,
                Gdiplus::RectF((float)px, (float)py, (float)pw, (float)ph), &sfCenter, &brCyan);
        } else if (studioClips_.empty() && studioOverlayClips_.empty()) {
            FillRoundRectGrad(g, (float)vx, (float)vy, (float)vw, (float)vh, (float)S(8), Gc(15, 20, 32), Gc(10, 14, 24));
            FillRoundRectGrad(g, (float)(vx + vw / 2 - S(22)), (float)(vy + vh / 2 - S(52)), (float)S(44), (float)S(44), (float)S(12),
                Gc(59, 130, 246, 120), Gc(124, 58, 237, 120));
            g.DrawString(L"▶", -1, &fTitle,
                Gdiplus::RectF((float)(vx + vw / 2 - S(22)), (float)(vy + vh / 2 - S(52)), (float)S(44), (float)S(44)), &sfCenter, &brText);
            g.DrawString(L"Sol taraftan klip seçip '+ V1' veya '+ V2'ye basın\nÖnizleme burada canlı olarak oynatılacak.", -1, &fBold,
                Gdiplus::RectF((float)vx, (float)(vy + S(14)), (float)vw, (float)(vh - S(14))), &sfCenter, &brMuted);
        } else {
            int chkIdx = -1;
            double chkLoc = 0.0, chkStart = 0.0;
            const bool inClipStage = MapTimelineToClip(studioPlayheadSec_, chkIdx, chkLoc, chkStart);
            int ovStageIdx = -1;
            double ovStageLoc = 0.0, ovStageStart = 0.0;
            const bool hasOvStage = MapTimelineToOverlayClip(studioPlayheadSec_, ovStageIdx, ovStageLoc, ovStageStart) && ovStageIdx >= 0;

            if (!inClipStage && !hasOvStage) {
                Gdiplus::Color gapCol = Gc(4, 6, 12);
                if (activeFx && activeFx->type == MontageTransitionType::FlashWhite) {
                    double u = std::max(0.0, std::min(1.0, (studioPlayheadSec_ - (activeFx->timelineSec - activeFx->durationSec * 0.5)) / std::max(0.1, activeFx->durationSec)));
                    uint8_t br = static_cast<uint8_t>(std::min(240.0, 220.0 * std::sin(u * 3.14159265)));
                    gapCol = Gc(br, br, br);
                }
                FillRoundRect(g, (float)vx, (float)vy, (float)vw, (float)vh, (float)S(8), gapCol);
                wchar_t gtxt[128] = L"Boşluk (Siyah Ekran)";
                for (const auto& sc : studioClips_) {
                    if (sc.timelineStartSec > studioPlayheadSec_) {
                        swprintf(gtxt, 128, L"Boşluk (Siyah Ekran)  •  Sonraki klip: %.1f sn",
                            sc.timelineStartSec - studioPlayheadSec_);
                        break;
                    }
                }
                g.DrawString(gtxt, -1, &fSmall,
                    Gdiplus::RectF((float)vx, (float)vy, (float)vw, (float)vh), &sfCenter, &brMuted);
            } else {
                if (!inClipStage) {
                    FillRoundRect(g, (float)vx, (float)vy, (float)vw, (float)vh, (float)S(8), Gc(4, 6, 12));
                    StrokeRoundRect(g, (float)vx, (float)vy, (float)vw, (float)vh, (float)S(8), Gc(52, 211, 153, 140), 1.4f);
                } else {
                    // Draw 4 outer corner resize L-brackets & knobs around V1 video frame
                    auto drawCornerHandle = [&](int cornerId, float cx, float cy, float dirX, float dirY) {
                        const bool activeCorner = (studioHoverStageCorner_ == cornerId) ||
                                                  (studioDragMode_ == 12 && static_cast<int>(std::lround(studioDragOrigD_)) == cornerId);
                        Gdiplus::Color col = activeCorner ? Gc(251, 191, 36) : Gc(186, 230, 253, 215);
                        Gdiplus::Pen pBr(col, activeCorner ? 3.2f : 2.2f);
                        float arm = (float)S(10);
                        float ox = cx - dirX * 3.0f;
                        float oy = cy - dirY * 3.0f;
                        g.DrawLine(&pBr, ox, oy, ox + dirX * arm, oy);
                        g.DrawLine(&pBr, ox, oy, ox, oy + dirY * arm);
                        float rad = activeCorner ? (float)S(4) : (float)S(3);
                        FillRoundRect(g, ox - rad, oy - rad, rad * 2.0f, rad * 2.0f, rad * 0.5f, col);
                    };
                    drawCornerHandle(1, (float)vSubRc.left,  (float)vSubRc.top,    +1.0f, +1.0f);
                    drawCornerHandle(2, (float)vSubRc.right, (float)vSubRc.top,    -1.0f, +1.0f);
                    drawCornerHandle(3, (float)vSubRc.left,  (float)vSubRc.bottom, +1.0f, -1.0f);
                    drawCornerHandle(4, (float)vSubRc.right, (float)vSubRc.bottom, -1.0f, -1.0f);
                }

                if (hasOvStage) {
                    const auto& ovC = studioOverlayClips_[static_cast<size_t>(ovStageIdx)];
                    MontageFrameSpec ovF;
                    ovF.scale = ovC.pipScale;
                    ovF.centerX = ovC.pipCenterX;
                    ovF.centerY = ovC.pipCenterY;
                    const RECT oSubRc = CalcVideoSubRect(canvasRc, ovF);
                    const bool ovSelNow = (studioSelOverlay_ == ovStageIdx) || (studioDragMode_ == 16);
                    StrokeRoundRect(g, (float)(oSubRc.left - 2), (float)(oSubRc.top - 2),
                        (float)((oSubRc.right - oSubRc.left) + 4), (float)((oSubRc.bottom - oSubRc.top) + 4),
                        (float)S(6), ovSelNow ? Gc(52, 211, 153, 240) : Gc(16, 185, 129, 190), ovSelNow ? 2.4f : 1.6f);
                    auto drawOvCorner = [&](int cid, float cx, float cy, float dirX, float dirY) {
                        const bool act = (studioHoverStageCorner_ == cid) ||
                                         (studioDragMode_ == 16 && static_cast<int>(std::lround(studioDragOrigD_)) == cid);
                        Gdiplus::Color col = act ? Gc(251, 191, 36) : Gc(52, 211, 153, 235);
                        Gdiplus::Pen pBr(col, act ? 3.2f : 2.2f);
                        float arm = (float)S(9);
                        float ox = cx - dirX * 3.0f;
                        float oy = cy - dirY * 3.0f;
                        g.DrawLine(&pBr, ox, oy, ox + dirX * arm, oy);
                        g.DrawLine(&pBr, ox, oy, ox, oy + dirY * arm);
                        float rad = act ? (float)S(4) : (float)S(3);
                        FillRoundRect(g, ox - rad, oy - rad, rad * 2.0f, rad * 2.0f, rad * 0.5f, col);
                    };
                    drawOvCorner(101, (float)oSubRc.left,  (float)oSubRc.top,    +1.0f, +1.0f);
                    drawOvCorner(102, (float)oSubRc.right, (float)oSubRc.top,    -1.0f, +1.0f);
                    drawOvCorner(103, (float)oSubRc.left,  (float)oSubRc.bottom, +1.0f, -1.0f);
                    drawOvCorner(104, (float)oSubRc.right, (float)oSubRc.bottom, -1.0f, -1.0f);

                    wchar_t ovlbl[64] = {};
                    swprintf(ovlbl, 64, L"⬒ V2 PiP %%%d", static_cast<int>(std::lround(ovC.pipScale * 100.0)));
                    float owB = (float)S(102), ohB = (float)S(20);
                    float oxB = static_cast<float>(oSubRc.left + S(4));
                    float oyB = static_cast<float>(std::max<int>(gm.stageRc.top + S(2), oSubRc.top - S(22)));
                    FillRoundRect(g, oxB, oyB, owB, ohB, 5.0f, Gc(10, 32, 26, 235));
                    StrokeRoundRect(g, oxB, oyB, owB, ohB, 5.0f, Gc(52, 211, 153), 1.2f);
                    Gdiplus::SolidBrush brEm(Gc(110, 231, 183));
                    g.DrawString(ovlbl, -1, &fTiny, Gdiplus::RectF(oxB + 3.0f, oyB, owB - 6.0f, ohB), &sfCenter, &brEm);
                }
            }
            if (activeFrm.scale < 0.995 || studioDragMode_ == 12) {
                wchar_t frlbl[64] = {};
                swprintf(frlbl, 64, L"⬓ Çerçeve %%%d (%.1f-%.1fs)",
                    static_cast<int>(std::lround(activeFrm.scale * 100.0)), activeFrm.startSec, activeFrm.endSec);
                float fwB = (float)S(172), fhB = (float)S(21);
                float fxB = static_cast<float>(vx + S(6));
                float fyB = static_cast<float>(gm.stageRc.top + S(2));
                FillRoundRect(g, fxB, fyB, fwB, fhB, 6.0f, Gc(14, 20, 36, 232));
                StrokeRoundRect(g, fxB, fyB, fwB, fhB, 6.0f, Gc(245, 158, 11), 1.2f);
                Gdiplus::SolidBrush brAm(Gc(251, 191, 36));
                g.DrawString(frlbl, -1, &fTiny, Gdiplus::RectF(fxB + 4.0f, fyB, fwB - 8.0f, fhB), &sfCenter, &brAm);
            }
            if (activeFx) {
                const auto& ap = GetFxPreset(activeFx->type);
                float badgeW = (float)S(168), badgeH = (float)S(22);
                float bxFx = static_cast<float>(vx + vw - badgeW - S(8));
                float byFx = static_cast<float>(gm.stageRc.top + S(2));
                FillRoundRect(g, bxFx, byFx, badgeW, badgeH, 6.0f, Gc(14, 20, 36, 232));
                StrokeRoundRect(g, bxFx, byFx, badgeW, badgeH, 6.0f, Gc(ap.r, ap.g, ap.b), 1.2f);
                std::wstring fxlbl = std::wstring(ap.glyph) + L" Efekt: " + ap.title;
                Gdiplus::SolidBrush brFxTxt(Gc(ap.r, ap.g, ap.b));
                g.DrawString(fxlbl.c_str(), -1, &fTiny, Gdiplus::RectF(bxFx + 4.0f, byFx, badgeW - 8.0f, badgeH), &sfCenter, &brFxTxt);
            }
        }
    }

    // ================= 4. TOOL BAR & DEDICATED AUDIO MIXER STRIP =================
    {
        Gdiplus::SolidBrush brBar(Gc(14, 18, 28));
        g.FillRectangle(&brBar, gm.leftW + 1, gm.toolY, cw - gm.leftW - 1, gm.toolH);
        Gdiplus::SolidBrush brMixBar(Gc(12, 16, 25));
        g.FillRectangle(&brMixBar, gm.leftW + 1, gm.toolRow2Y, cw - gm.leftW - 1, gm.toolRow2H);
        Gdiplus::Pen pLine(Gc(34, 44, 66), 1.0f);
        g.DrawLine(&pLine, gm.leftW, gm.toolY, cw, gm.toolY);
        g.DrawLine(&pLine, gm.leftW, gm.toolRow2Y, cw, gm.toolRow2Y);
        g.DrawLine(&pLine, 0, gm.timelineTop, cw, gm.timelineTop);

        int bx = gm.leftW + S(10);
        int by = gm.toolY + S(5);
        bool hasClipSel = (studioSelClip_ >= 0 && studioSelClip_ < static_cast<int>(studioClips_.size()));
        bool hasOvrSel = (studioSelOverlay_ >= 0 && studioSelOverlay_ < static_cast<int>(studioOverlayClips_.size()));
        bool hasMusSel = (studioSelMusic_ >= 0 && studioSelMusic_ < static_cast<int>(studioMusic_.size()));
        bool hasFxSel = (studioSelFx_ >= 0 && studioSelFx_ < static_cast<int>(studioTransitions_.size()));
        bool hasFrmSel = (studioSelFrame_ >= 0 && studioSelFrame_ < static_cast<int>(studioFrames_.size()));
        bool canSplit = false;
        if (!studioClips_.empty() && !trimBusy_) {
            int si = -1; double lSec = 0, cStart = 0;
            if (MapTimelineToClip(studioPlayheadSec_, si, lSec, cStart) && si >= 0) {
                const auto& sc = studioClips_[static_cast<size_t>(si)];
                canSplit = (lSec > sc.trimStartSec + 0.25 && lSec < sc.trimEndSec - 0.25);
            }
        }

        // Row 1: Edit Tools (left) + Transport (center) + Timeline Zoom (right)
        addBtnPx(ui::BTN_STU_SPLIT, bx, by, S(60), S(26), L"✂ Böl",
            Gc(30, 41, 66), Gc(48, 64, 102), Gc(71, 85, 118), canSplit, true);
        addBtnPx(ui::BTN_STU_DELETE, bx + S(64), by, S(44), S(26), L"Sil",
            Gc(127, 29, 29), Gc(185, 28, 28), Gc(248, 113, 113), !trimBusy_ && (hasClipSel || hasOvrSel || hasMusSel || hasFxSel || hasFrmSel), true);
        addBtnPx(ui::BTN_STU_MOVE_LEFT, bx + S(112), by, S(26), S(26), L"◀",
            Gc(26, 33, 50), Gc(40, 50, 76), Gc(56, 70, 104), !trimBusy_ && hasClipSel && studioSelClip_ > 0, true);
        addBtnPx(ui::BTN_STU_MOVE_RIGHT, bx + S(140), by, S(26), S(26), L"▶",
            Gc(26, 33, 50), Gdiplus::Color(40, 50, 76), Gc(56, 70, 104),
            !trimBusy_ && hasClipSel && (studioSelClip_ + 1 < static_cast<int>(studioClips_.size())), true);

        wchar_t spdLbl[24] = L"Hız: 1.0x";
        if (hasOvrSel) swprintf(spdLbl, 24, L"Hız: %.1fx", studioOverlayClips_[static_cast<size_t>(studioSelOverlay_)].speed);
        else if (hasClipSel) swprintf(spdLbl, 24, L"Hız: %.1fx", studioClips_[static_cast<size_t>(studioSelClip_)].speed);
        addBtnPx(ui::BTN_STU_SPEED, bx + S(170), by, S(68), S(26), spdLbl,
            Gc(26, 33, 50), Gc(40, 50, 76), Gc(56, 70, 104), !trimBusy_ && (hasClipSel || hasOvrSel), true);
        addBtnPx(ui::BTN_STU_TOGGLE_TRACK, bx + S(242), by, S(72), S(26),
            hasOvrSel ? L"↓ V1'e" : L"↑ V2'ye",
            hasOvrSel ? Gc(30, 58, 138) : Gc(14, 116, 144),
            hasOvrSel ? Gc(37, 99, 235) : Gc(16, 185, 129),
            hasOvrSel ? Gc(96, 165, 250) : Gc(52, 211, 153),
            !trimBusy_ && (hasClipSel || hasOvrSel), true);

        int tx = std::max(bx + S(320), (gm.leftW + cw) / 2 - S(72));
        addBtnPx(ui::BTN_STU_TO_START, tx, by, S(28), S(26), L"⏮",
            Gc(26, 33, 50), Gc(40, 50, 76), Gc(56, 70, 104), !trimBusy_ && (!studioClips_.empty() || !studioOverlayClips_.empty()), true);
        addBtnPx(ui::BTN_STU_PLAYPAUSE, tx + S(32), by, S(34), S(26), studioPlaying_ ? L"⏸" : L"▶",
            Gc(37, 99, 235), Gc(59, 130, 246), Gc(96, 165, 250), !trimBusy_ && (!studioClips_.empty() || !studioOverlayClips_.empty()), true);

        addBtnPx(ui::BTN_STU_ZOOM_OUT, cw - S(100), by + 1, S(26), S(24), L"-",
            Gc(26, 33, 50), Gc(40, 50, 76), Gc(56, 70, 104), true, true);
        addBtnPx(ui::BTN_STU_ZOOM_IN, cw - S(70), by + 1, S(26), S(24), L"+",
            Gc(26, 33, 50), Gc(40, 50, 76), Gc(56, 70, 104), true, true);
        addBtnPx(ui::BTN_STU_ZOOM_FIT, cw - S(40), by + 1, S(30), S(24), L"Fit",
            Gc(26, 33, 50), Gc(40, 50, 76), Gc(56, 70, 104), true, true);

        // Row 2: Selected Clip / Music Audio Mixer Sliders
        auto drawMiniSlider = [&](RECT sr, int pct, Gdiplus::Color fillCol) {
            FillRoundRect(g, (float)sr.left, (float)(sr.top + S(6)), (float)(sr.right - sr.left), (float)S(5), 2.5f, Gc(34, 42, 62));
            float r = std::max(0.0f, std::min(1.0f, static_cast<float>(pct) / 200.0f));
            float fw = (sr.right - sr.left) * r;
            if (fw >= 2.0f) FillRoundRect(g, (float)sr.left, (float)(sr.top + S(6)), fw, (float)S(5), 2.5f, fillCol);
            float kx = sr.left + fw - S(5);
            FillRoundRect(g, kx, (float)(sr.top + S(2)), (float)S(10), (float)S(13), 5.0f, Gc(242, 246, 255));
        };

        int mby = gm.toolRow2Y + S(5);
        if (hasFrmSel) {
            const auto& fr = studioFrames_[static_cast<size_t>(studioSelFrame_)];
            wchar_t frTag[80] = {};
            swprintf(frTag, 80, L"⬓ Çerçeve %%%d (%.1f-%.1fs)",
                static_cast<int>(std::lround(fr.scale * 100.0)), fr.startSec, fr.endSec);
            Gdiplus::SolidBrush brAm(Gc(251, 191, 36));
            g.DrawString(frTag, -1, &fTiny,
                Gdiplus::RectF((float)bx, (float)mby, (float)S(182), (float)S(24)), &sfLeft, &brAm);
            addBtnPx(ui::BTN_STU_FRM_SET_START, bx + S(186), mby, S(86), S(24), L"Baş = İmleç",
                Gc(28, 38, 60), Gc(48, 66, 104), Gc(245, 158, 11), !trimBusy_, true);
            addBtnPx(ui::BTN_STU_FRM_SET_END, bx + S(278), mby, S(86), S(24), L"Bit = İmleç",
                Gc(28, 38, 60), Gc(48, 66, 104), Gc(245, 158, 11), !trimBusy_, true);
            addBtnPx(ui::BTN_STU_FRM_RESET, bx + S(370), mby, S(86), S(24), L"%100 Sıfırla",
                Gc(127, 29, 29), Gc(185, 28, 28), Gc(248, 113, 113), !trimBusy_, true);
        } else if (hasFxSel) {
            const auto& fx = studioTransitions_[static_cast<size_t>(studioSelFx_)];
            const auto& fp = GetFxPreset(fx.type);
            wchar_t fxTag[80] = {};
            swprintf(fxTag, 80, L"%ls %ls @%.1fs", fp.glyph, fp.title, fx.timelineSec);
            Gdiplus::SolidBrush brFx(Gc(fp.r, fp.g, fp.b));
            g.DrawString(fxTag, -1, &fTiny,
                Gdiplus::RectF((float)bx, (float)mby, (float)S(156), (float)S(24)), &sfLeft, &brFx);
            addBtnPx(ui::BTN_STU_FX_TYPE, bx + S(160), mby, S(96), S(24), L"Efekt Değiştir",
                Gc(28, 38, 60), Gc(48, 66, 104), Gc(fp.r, fp.g, fp.b), !trimBusy_, true);
            wchar_t dLbl[32] = {};
            swprintf(dLbl, 32, L"Süre: %.2fs", fx.durationSec);
            addBtnPx(ui::BTN_STU_FX_DUR, bx + S(262), mby, S(82), S(24), dLbl,
                Gc(28, 38, 60), Gc(48, 66, 104), Gc(96, 165, 250), !trimBusy_, true);
            addBtnPx(ui::BTN_STU_FX_TO_PH, bx + S(350), mby, S(92), S(24), L"İmlece Taşı",
                Gc(28, 38, 60), Gc(48, 66, 104), Gc(56, 189, 248), !trimBusy_, true);
        } else if (hasMusSel) {
            const auto& m = studioMusic_[static_cast<size_t>(studioSelMusic_)];
            wchar_t selTag[64] = {};
            swprintf(selTag, 64, L"♪ Müzik @%.1fs", m.timelineStartSec);
            g.DrawString(selTag, -1, &fTiny,
                Gdiplus::RectF((float)bx, (float)mby, (float)S(118), (float)S(24)), &sfLeft, &brPurple);
            drawMiniSlider(gm.musSlRc, m.volPct, Gc(168, 85, 247));
            wchar_t ml[24] = {};
            swprintf(ml, 24, L"%%%d", m.volPct);
            g.DrawString(ml, -1, &fTiny,
                Gdiplus::RectF((float)(gm.musSlRc.right + S(6)), (float)mby, (float)S(38), (float)S(24)), &sfLeft, &brPurple);
            addBtnPx(ui::BTN_STU_MUS_FADEIN, gm.musSlRc.right + S(48), mby, S(76), S(24),
                m.fadeIn ? L"Giriş Fade ✓" : L"Giriş Fade",
                m.fadeIn ? Gc(109, 40, 217) : Gc(26, 33, 50), Gc(124, 58, 237), Gc(167, 139, 250), !trimBusy_, true);
            addBtnPx(ui::BTN_STU_MUS_FADEOUT, gm.musSlRc.right + S(130), mby, S(76), S(24),
                m.fadeOut ? L"Çıkış Fade ✓" : L"Çıkış Fade",
                m.fadeOut ? Gc(109, 40, 217) : Gc(26, 33, 50), Gc(124, 58, 237), Gc(167, 139, 250), !trimBusy_, true);
        } else if (hasOvrSel || hasClipSel || !studioClips_.empty() || !studioOverlayClips_.empty()) {
            const bool isOvAudio = hasOvrSel || (!hasClipSel && studioClips_.empty() && !studioOverlayClips_.empty());
            int ci = isOvAudio ? (hasOvrSel ? studioSelOverlay_ : 0) : (hasClipSel ? studioSelClip_ : 0);
            const auto& c = isOvAudio
                ? studioOverlayClips_[static_cast<size_t>(ci)]
                : studioClips_[static_cast<size_t>(ci)];
            wchar_t clbl[32] = {};
            swprintf(clbl, 32, isOvAudio ? L"Üst #%d Ses:" : L"Klip #%d Ses:", ci + 1);
            g.DrawString(clbl, -1, &fTiny,
                Gdiplus::RectF((float)bx, (float)mby, (float)S(72), (float)S(24)), &sfLeft, &brCyan);

            addBtnPx(ui::BTN_STU_GAME_MUTE, bx + S(74), mby, S(86), S(24),
                c.gameVolPct == 0 ? L"Oyun: Sustu" : L"Oyun Sesi",
                c.gameVolPct == 0 ? Gc(153, 27, 27) : Gc(24, 34, 54), Gc(44, 62, 92), Gc(56, 189, 248, 120), !trimBusy_, true);
            drawMiniSlider(gm.gameSlRc, c.gameVolPct, Gc(56, 189, 248));
            wchar_t gl[24] = {};
            swprintf(gl, 24, L"%%%d", c.gameVolPct);
            g.DrawString(gl, -1, &fTiny,
                Gdiplus::RectF((float)(gm.gameSlRc.right + S(6)), (float)mby, (float)S(38), (float)S(24)), &sfLeft, &brCyan);

            if (c.hasMultiTrack) {
                addBtnPx(ui::BTN_STU_MIC_MUTE, gm.gameSlRc.right + S(48), mby, S(56), S(24),
                    c.micVolPct == 0 ? L"Mic×" : L"Mikrofon",
                    c.micVolPct == 0 ? Gc(153, 27, 27) : Gc(24, 34, 54), Gc(44, 62, 92), Gc(52, 211, 153, 120), !trimBusy_, true);
                drawMiniSlider(gm.micSlRc, c.micVolPct, Gc(52, 211, 153));
                wchar_t ml[24] = {};
                swprintf(ml, 24, L"%%%d", c.micVolPct);
                g.DrawString(ml, -1, &fTiny,
                    Gdiplus::RectF((float)(gm.micSlRc.right + S(6)), (float)mby, (float)S(38), (float)S(24)), &sfLeft, &brText);
            }
        } else {
            g.DrawString(L"Klip veya MP3 seçtiğinizde ses ayarları burada görünür.", -1, &fTiny,
                Gdiplus::RectF((float)bx, (float)mby, (float)S(380), (float)S(24)), &sfLeft, &brMuted);
        }

        if (!footerMsg_.empty() && !trimBusy_) {
            int usedRight = bx + S(390);
            if (hasFrmSel) usedRight = bx + S(464);
            else if (hasFxSel) usedRight = bx + S(450);
            else if (hasMusSel) usedRight = gm.musSlRc.right + S(214);
            else if (hasOvrSel || hasClipSel || !studioClips_.empty() || !studioOverlayClips_.empty()) {
                const bool isOvAudio = hasOvrSel || (!hasClipSel && studioClips_.empty() && !studioOverlayClips_.empty());
                int ci = isOvAudio ? (hasOvrSel ? studioSelOverlay_ : 0) : (hasClipSel ? studioSelClip_ : 0);
                const auto& c = isOvAudio
                    ? studioOverlayClips_[static_cast<size_t>(ci)]
                    : studioClips_[static_cast<size_t>(ci)];
                usedRight = c.hasMultiTrack
                    ? (gm.micSlRc.right + S(48)) : (gm.gameSlRc.right + S(48));
            }
            int availR = cw - S(10) - usedRight;
            const bool isErr = (footerMsg_.find(L"başarısız") != std::wstring::npos ||
                                footerMsg_.find(L"Hata") != std::wstring::npos ||
                                footerMsg_.find(L"okunamadı") != std::wstring::npos ||
                                footerMsg_.find(L"bulunamadı") != std::wstring::npos ||
                                footerMsg_.find(L"olmalı") != std::wstring::npos);
            if (availR >= S(150)) {
                int pw = std::min(availR, S(420));
                int px = cw - S(10) - pw;
                FillRoundRect(g, (float)px, (float)mby, (float)pw, (float)S(24), (float)S(6),
                    isErr ? Gc(68, 20, 26) : Gc(18, 28, 46));
                StrokeRoundRect(g, (float)px, (float)mby, (float)pw, (float)S(24), (float)S(6),
                    isErr ? Gc(248, 113, 113) : Gc(56, 189, 248, 130));
                Gdiplus::SolidBrush brSt(isErr ? Gc(254, 202, 202) : Gc(165, 243, 252));
                g.DrawString(footerMsg_.c_str(), -1, &fTiny,
                    Gdiplus::RectF((float)(px + S(8)), (float)mby, (float)(pw - S(16)), (float)S(24)), &sfLeft, &brSt);
            } else if (isErr) {
                FillRoundRect(g, (float)S(8), (float)(gm.timelineTop - S(28)), (float)(gm.leftW - S(16)), (float)S(24), (float)S(6),
                    Gc(68, 20, 26, 235));
                StrokeRoundRect(g, (float)S(8), (float)(gm.timelineTop - S(28)), (float)(gm.leftW - S(16)), (float)S(24), (float)S(6),
                    Gc(248, 113, 113));
                Gdiplus::SolidBrush brSt(Gc(254, 202, 202));
                g.DrawString(footerMsg_.c_str(), -1, &fTiny,
                    Gdiplus::RectF((float)S(14), (float)(gm.timelineTop - S(28)), (float)(gm.leftW - S(28)), (float)S(24)), &sfLeft, &brSt);
            }
        }
    }

    // ================= 5. BOTTOM MULTI-TRACK TIMELINE =================
    {
        Gdiplus::SolidBrush brTlBg(Gc(11, 14, 22));
        g.FillRectangle(&brTlBg, 0, gm.timelineTop + 1, cw, ch - gm.timelineTop);

        // Track headers column (sticky left)
        Gdiplus::SolidBrush brHdrBg(Gc(15, 19, 30));
        g.FillRectangle(&brHdrBg, 0, gm.timelineTop + 1, gm.hdrW, ch - gm.timelineTop);
        Gdiplus::Pen pGrid(Gc(30, 38, 56), 1.0f);
        g.DrawLine(&pGrid, gm.hdrW, gm.timelineTop, gm.hdrW, ch);
        g.DrawLine(&pGrid, 0, gm.timelineTop + gm.rulerH, cw, gm.timelineTop + gm.rulerH);

        g.DrawString(L"Zaman Çizelgesi", -1, &fTiny,
            Gdiplus::RectF((float)S(8), (float)gm.timelineTop, (float)(gm.hdrW - S(14)), (float)gm.rulerH), &sfLeft, &brMuted);

        auto drawTrackHdr = [&](int top, int h, const wchar_t* tag, const wchar_t* sub, Gdiplus::Color pillCol) {
            FillRoundRect(g, (float)S(8), (float)(top + S(6)), (float)S(26), (float)S(18), (float)S(5), pillCol);
            g.DrawString(tag, -1, &fTiny, Gdiplus::RectF((float)S(8), (float)(top + S(6)), (float)S(26), (float)S(18)), &sfCenter, &brText);
            g.DrawString(sub, -1, &fSmall,
                Gdiplus::RectF((float)S(38), (float)(top + S(5)), (float)(gm.hdrW - S(44)), (float)S(20)), &sfLeft, &brText);
            g.DrawLine(&pGrid, 0, top + h + S(2), cw, top + h + S(2));
        };
        drawTrackHdr(gm.v2Top, gm.v2H, L"V2", L"Üst / PiP", Gc(16, 185, 129));
        drawTrackHdr(gm.v1Top, gm.v1H, L"V1", L"Video", Gc(37, 99, 235));
        drawTrackHdr(gm.a1Top, gm.a1H, L"A1", L"Klip Sesi", Gc(14, 116, 144));
        drawTrackHdr(gm.m1Top, gm.m1H, L"M1", L"MP3 / Müzik", Gc(124, 58, 237));
        addBtnPx(ui::BTN_STU_PICK_MP3, S(10), gm.m1Top + S(26), gm.hdrW - S(20), S(20), L"+ MP3 Ekle",
            Gc(91, 33, 182), Gc(124, 58, 237), Gc(167, 139, 250), !trimBusy_, true);

        // Clip drawing strictly inside scrollable track viewport (allowing slight breath room left of 0:00)
        g.SetClip(Gdiplus::Rect(gm.hdrW + 1, gm.timelineTop,
            cw - gm.hdrW - 1, ch - gm.timelineTop));

        const double maxScroll = std::max(0.0, totalDur + 4.0 - (gm.tlViewRc.right - gm.tlViewRc.left) / studioPxPerSec_);
        studioTimelineScrollSec_ = std::max(0.0, std::min(studioTimelineScrollSec_, maxScroll));
        auto secToX = [&](double s) -> float {
            return static_cast<float>(gm.tlViewRc.left + (s - studioTimelineScrollSec_) * studioPxPerSec_);
        };

        // Adaptive Time Ruler ticks (stays legible from sub-second zoom out to ~60+ minutes)
        static constexpr int kMajorSteps[] = { 1, 2, 5, 10, 15, 30, 60, 120, 300, 600, 900, 1800 };
        int majorStep = 1800;
        for (int cand : kMajorSteps) {
            if (static_cast<double>(cand) * studioPxPerSec_ >= S(56)) {
                majorStep = cand;
                break;
            }
        }
        int minorStep = (majorStep >= 300) ? (majorStep / 5)
                      : (majorStep >= 120) ? 30
                      : (majorStep >= 60)  ? 15
                      : (majorStep >= 30)  ? 10
                      : (majorStep >= 15)  ? 5
                      : (majorStep >= 10)  ? 2
                      : 1;
        if (static_cast<double>(minorStep) * studioPxPerSec_ < S(8)) {
            minorStep = majorStep;
        }
        int firstTick = std::max(0, (static_cast<int>(std::floor(studioTimelineScrollSec_)) / minorStep) * minorStep - minorStep);
        int maxSecTick = static_cast<int>(std::ceil(studioTimelineScrollSec_ + (gm.tlViewRc.right - gm.tlViewRc.left) / studioPxPerSec_)) + majorStep;
        Gdiplus::Pen pTick(Gc(58, 70, 96), 1.0f);
        for (int s = firstTick; s <= maxSecTick; s += minorStep) {
            float x = secToX(static_cast<double>(s));
            if (x < gm.tlViewRc.left - S(24)) continue;
            bool major = (s % majorStep == 0);
            g.DrawLine(&pTick, x, (float)(gm.timelineTop + (major ? S(14) : S(20))), x, (float)(gm.timelineTop + gm.rulerH));
            if (major) {
                wchar_t tb[16] = {};
                swprintf(tb, 16, L"%d:%02d", s / 60, s % 60);
                g.DrawString(tb, -1, &fTiny, Gdiplus::RectF(x + 2, (float)(gm.timelineTop + 1), (float)S(48), (float)S(14)), &sfLeft, &brMuted);
            }
        }

        // Video (V1) and Audio (A1) clip blocks with Anlık Klip filmstrip, live L/R cut preview & gap indicators
        bool hasTrimBadge = false;
        float trimBadgeX = 0.0f;
        int trimBadgeTrackY = gm.v1Top;
        std::wstring trimBadgeText;

        // V2 Overlay / PiP Track Blocks (independent free placement overlapping V1)
        if (studioOverlayClips_.empty()) {
            g.DrawString(L"Üst katman (V2 / PiP) boş — Soldan '+ V2' ile veya '↑ V2'ye' butonuyla aynı anda oynayan ikinci klip ekleyin",
                -1, &fTiny,
                Gdiplus::RectF((float)(gm.tlViewRc.left + S(12)), (float)gm.v2Top,
                    (float)std::max(S(200), static_cast<int>(gm.tlViewRc.right - gm.tlViewRc.left) - S(24)), (float)gm.v2H),
                &sfLeft, &brMuted);
        } else {
            for (size_t i = 0; i < studioOverlayClips_.size(); ++i) {
                const auto& ov = studioOverlayClips_[i];
                double outDur = ClipOutDur(ov);
                double drawStartSec = std::max(0.0, ov.timelineStartSec);
                float bx = secToX(drawStartSec);
                float bw = std::max<float>((float)S(14), static_cast<float>(outDur * studioPxPerSec_));
                bool sel = (studioSelOverlay_ == static_cast<int>(i));
                const bool isOvTrim = ((studioDragMode_ == 17 || studioDragMode_ == 18) && studioDragIdx_ == static_cast<int>(i));
                const bool isOvMove = (studioDragMode_ == 19 && studioClipDragged_ && studioDragIdx_ == static_cast<int>(i));

                FillRoundRectGrad(g, bx + 1.0f, (float)gm.v2Top, bw - 2.0f, (float)gm.v2H, (float)S(6),
                    sel ? Gc(16, 120, 92) : Gc(14, 74, 58),
                    sel ? Gc(10, 82, 64) : Gc(10, 48, 38));
                if (bw >= S(36)) {
                    HBITMAP ovMini = getMiniThumb(ov.path);
                    if (ovMini) {
                        Gdiplus::Bitmap bmp(ovMini, nullptr);
                        Gdiplus::Region prevClip;
                        g.GetClip(&prevClip);
                        g.SetClip(Gdiplus::RectF(bx + 2.0f, (float)(gm.v2Top + 2), std::max(1.0f, bw - 4.0f), (float)(gm.v2H - 4)), Gdiplus::CombineModeIntersect);
                        int tileW = std::max(S(44), (gm.v2H * 16) / 9);
                        for (float ttx = bx + 2.0f; ttx < bx + bw - 2.0f; ttx += static_cast<float>(tileW + 2)) {
                            // Görünmeyen karoları çizme
                            if (ttx > static_cast<float>(cw)) break;
                            if (ttx + static_cast<float>(tileW) < static_cast<float>(gm.hdrW)) continue;
                            g.DrawImage(&bmp, ttx, static_cast<Gdiplus::REAL>(gm.v2Top + 2),
                                static_cast<Gdiplus::REAL>(tileW), static_cast<Gdiplus::REAL>(gm.v2H - 4));
                        }
                        g.SetClip(&prevClip);
                        FillRoundRectGrad(g, bx + 2.0f, (float)(gm.v2Top + 2), bw - 4.0f, (float)(gm.v2H - 4), (float)S(5),
                            Gc(10, 34, 28, 190), Gc(10, 44, 36, 135));
                    }
                }
                StrokeRoundRect(g, bx + 1.0f, (float)gm.v2Top, bw - 2.0f, (float)gm.v2H, (float)S(6),
                    sel ? Gc(52, 211, 153) : Gc(16, 185, 129, 150), sel ? 1.8f : 1.0f);

                wchar_t ovTitle[160] = {};
                swprintf(ovTitle, 160, L"⬒ #%zu %ls (%.1fx • %%%d)", i + 1, ov.name.c_str(),
                    ov.speed, static_cast<int>(std::lround(ov.pipScale * 100.0)));
                g.DrawString(ovTitle, -1, &fTiny,
                    Gdiplus::RectF(bx + S(9), (float)(gm.v2Top + S(2)), std::max(8.0f, bw - S(18)), (float)(gm.v2H - S(4))),
                    &sfLeft, &brText);

                const bool activeOvL = (isOvTrim && studioDragMode_ == 17) ||
                                       (studioHoverOverlayIdx_ == static_cast<int>(i) && studioHoverOverlaySide_ < 0);
                const bool activeOvR = (isOvTrim && studioDragMode_ == 18) ||
                                       (studioHoverOverlayIdx_ == static_cast<int>(i) && studioHoverOverlaySide_ > 0);
                if (bw >= S(14)) {
                    float gl = activeOvL ? (float)S(7) : (sel ? (float)S(5) : (float)S(4));
                    float gr = activeOvR ? (float)S(7) : (sel ? (float)S(5) : (float)S(4));
                    FillRoundRect(g, bx + 2.0f, (float)(gm.v2Top + S(4)), gl, (float)(gm.v2H - S(8)), 2.0f,
                        activeOvL ? Gc(209, 250, 229) : (sel ? Gc(52, 211, 153) : Gc(110, 231, 183, 140)));
                    FillRoundRect(g, bx + bw - 2.0f - gr, (float)(gm.v2Top + S(4)), gr, (float)(gm.v2H - S(8)), 2.0f,
                        activeOvR ? Gc(209, 250, 229) : (sel ? Gc(52, 211, 153) : Gc(110, 231, 183, 140)));
                }
                if (isOvTrim || isOvMove) {
                    hasTrimBadge = true;
                    trimBadgeX = isOvTrim ? ((studioDragMode_ == 17) ? bx : (bx + bw)) : (bx + bw * 0.5f);
                    trimBadgeTrackY = gm.v2Top;
                    wchar_t ob[80] = {};
                    if (isOvMove) {
                        swprintf(ob, 80, L"Üst #%zu Konum: %ls", i + 1, FormatSecTenths(drawStartSec).c_str());
                    } else {
                        swprintf(ob, 80, L"Üst Kesim: %ls (%.1fs)",
                            FormatSecTenths(studioDragMode_ == 17 ? ov.trimStartSec : ov.trimEndSec).c_str(), outDur);
                    }
                    trimBadgeText = ob;
                }
            }
        }

        double prevClipEnd = 0.0;
        for (size_t i = 0; i < studioClips_.size(); ++i) {
            const auto& c = studioClips_[i];
            double outDur = ClipOutDur(c);
            double drawStartSec = std::max(0.0, c.timelineStartSec);
            double drawEndSec = drawStartSec + outDur;
            const bool isTrimDragging = ((studioDragMode_ == 2 || studioDragMode_ == 3) && studioDragIdx_ == static_cast<int>(i));
            const bool isMoveDragging = (studioDragMode_ == 10 && studioClipDragged_ && studioDragIdx_ == static_cast<int>(i));

            // Render subtle gap indicator whenever there is empty black space before this clip
            if (drawStartSec - prevClipEnd > 0.05) {
                float gx0 = secToX(prevClipEnd);
                float gx1 = secToX(drawStartSec);
                float gw = gx1 - gx0;
                if (gw >= 4.0f) {
                    FillRoundRect(g, gx0 + 1.0f, (float)(gm.v1Top + S(2)), gw - 2.0f, (float)(gm.v1H - S(4)), (float)S(5), Gc(16, 20, 32, 165));
                    Gdiplus::Pen pGap(Gc(71, 85, 105, 135), 1.0f);
                    pGap.SetDashStyle(Gdiplus::DashStyleDash);
                    g.DrawRectangle(&pGap, gx0 + 1.5f, (float)(gm.v1Top + S(2)), std::max(1.0f, gw - 3.0f), (float)(gm.v1H - S(4)));
                    if (gw >= S(54)) {
                        wchar_t gapLbl[32] = {};
                        swprintf(gapLbl, 32, L"%.1fs boşluk", drawStartSec - prevClipEnd);
                        g.DrawString(gapLbl, -1, &fTiny,
                            Gdiplus::RectF(gx0 + 3.0f, (float)gm.v1Top, gw - 6.0f, (float)gm.v1H), &sfCenter, &brMuted);
                    }
                }
            }

            if (isTrimDragging) {
                double origStart = studioDragOrigB_;
                double origEnd = studioDragOrigB_ + studioDragOrigC_;
                if (studioDragMode_ == 2) {
                    if (drawStartSec > origStart + 0.01) {
                        float gx0 = secToX(origStart);
                        float gx1 = secToX(drawStartSec);
                        float gw = std::max(2.0f, gx1 - gx0);
                        FillRoundRect(g, gx0 + 1.0f, (float)gm.v1Top, gw - 1.0f, (float)gm.v1H, (float)S(5), Gc(38, 22, 34, 175));
                        StrokeRoundRect(g, gx0 + 1.0f, (float)gm.v1Top, gw - 1.0f, (float)gm.v1H, (float)S(5), Gc(248, 113, 113, 130), 1.0f);
                        FillRoundRect(g, gx0 + 1.0f, (float)gm.a1Top, gw - 1.0f, (float)gm.a1H, (float)S(5), Gc(38, 22, 34, 150));
                        if (gw >= S(46)) {
                            wchar_t cutLbl[32] = {};
                            swprintf(cutLbl, 32, L"-%.1fs", drawStartSec - origStart);
                            g.DrawString(cutLbl, -1, &fTiny,
                                Gdiplus::RectF(gx0 + 3.0f, (float)gm.v1Top, gw - 6.0f, (float)gm.v1H), &sfCenter, &brMuted);
                        }
                    }
                    hasTrimBadge = true;
                    trimBadgeX = secToX(drawStartSec);
                    trimBadgeTrackY = gm.v1Top;
                    wchar_t btxt[64] = {};
                    double deltaSrc = c.trimStartSec - studioDragOrigA_;
                    swprintf(btxt, 64, L"Baş: %ls  (%+.1fs)", FormatSecTenths(c.trimStartSec).c_str(), deltaSrc);
                    trimBadgeText = btxt;
                } else {
                    if (drawEndSec < origEnd - 0.01) {
                        float gx0 = secToX(drawEndSec);
                        float gx1 = secToX(origEnd);
                        float gw = std::max(2.0f, gx1 - gx0);
                        FillRoundRect(g, gx0, (float)gm.v1Top, gw - 1.0f, (float)gm.v1H, (float)S(5), Gc(38, 22, 34, 175));
                        StrokeRoundRect(g, gx0, (float)gm.v1Top, gw - 1.0f, (float)gm.v1H, (float)S(5), Gc(248, 113, 113, 130), 1.0f);
                        FillRoundRect(g, gx0, (float)gm.a1Top, gw - 1.0f, (float)gm.a1H, (float)S(5), Gc(38, 22, 34, 150));
                        if (gw >= S(46)) {
                            wchar_t cutLbl[32] = {};
                            swprintf(cutLbl, 32, L"-%.1fs", origEnd - drawEndSec);
                            g.DrawString(cutLbl, -1, &fTiny,
                                Gdiplus::RectF(gx0 + 3.0f, (float)gm.v1Top, gw - 6.0f, (float)gm.v1H), &sfCenter, &brMuted);
                        }
                    }
                    hasTrimBadge = true;
                    trimBadgeX = secToX(drawEndSec);
                    trimBadgeTrackY = gm.v1Top;
                    wchar_t btxt[64] = {};
                    if (c.trimEndSec >= c.sourceDurSec - 0.01) {
                        swprintf(btxt, 64, L"Son: %ls (Tam Süre)", FormatSecTenths(c.trimEndSec).c_str());
                    } else {
                        swprintf(btxt, 64, L"Son: %ls  (Süre %.1fs)", FormatSecTenths(c.trimEndSec).c_str(), outDur);
                    }
                    trimBadgeText = btxt;
                }
            } else if (isMoveDragging) {
                hasTrimBadge = true;
                trimBadgeX = secToX(drawStartSec);
                trimBadgeTrackY = gm.v1Top;
                double gapBefore = std::max(0.0, drawStartSec - prevClipEnd);
                wchar_t btxt[80] = {};
                if (gapBefore > 0.04) {
                    swprintf(btxt, 80, L"Konum: %ls (+%.1fs boşluk)", FormatSecTenths(drawStartSec).c_str(), gapBefore);
                } else {
                    swprintf(btxt, 80, L"Konum: %ls", FormatSecTenths(drawStartSec).c_str());
                }
                trimBadgeText = btxt;
            }
            const bool isDraggingThis = isTrimDragging;
            const double gapBeforeThis = drawStartSec - prevClipEnd;
            prevClipEnd = drawEndSec;

            float bx = secToX(drawStartSec);
            float bxRight = secToX(drawEndSec);
            float bw = std::max<float>((float)S(16), bxRight - bx);
            bool sel = (studioSelClip_ == static_cast<int>(i));

            // V1 block with subtle filmstrip thumbnail tiling + Anlık Klip dark-blue gradient overlay
            FillRoundRectGrad(g, bx + 1.0f, (float)gm.v1Top, bw - 2.0f, (float)gm.v1H, (float)S(7),
                sel ? Gc(34, 62, 120) : Gc(22, 31, 52),
                sel ? Gc(20, 38, 78) : Gc(15, 21, 36));
            if (bw >= S(36)) {
                HBITMAP v1Mini = getMiniThumb(c.path);
                if (v1Mini) {
                    Gdiplus::Bitmap bmp(v1Mini, nullptr);
                    Gdiplus::Region prevClip;
                    g.GetClip(&prevClip);
                    g.SetClip(Gdiplus::RectF(bx + 2.0f, (float)(gm.v1Top + 2), std::max(1.0f, bw - 4.0f), (float)(gm.v1H - 4)), Gdiplus::CombineModeIntersect);
                    int tileW = std::max(S(56), (gm.v1H * 16) / 9);
                    for (float tx = bx + 2.0f; tx < bx + bw - 2.0f; tx += static_cast<float>(tileW + 2)) {
                        // Görünmeyen karoları çizme
                        if (tx > static_cast<float>(cw)) break;
                        if (tx + static_cast<float>(tileW) < static_cast<float>(gm.hdrW)) continue;
                        g.DrawImage(&bmp, tx, static_cast<Gdiplus::REAL>(gm.v1Top + 2),
                            static_cast<Gdiplus::REAL>(tileW), static_cast<Gdiplus::REAL>(gm.v1H - 4));
                    }
                    g.SetClip(&prevClip);
                    FillRoundRectGrad(g, bx + 2.0f, (float)(gm.v1Top + 2), bw - 4.0f, (float)(gm.v1H - 4), (float)S(6),
                        Gc(12, 18, 34, 200), Gc(15, 22, 40, 145));
                }
            }
            StrokeRoundRect(g, bx + 1.0f, (float)gm.v1Top, bw - 2.0f, (float)gm.v1H, (float)S(7),
                sel ? Gc(56, 189, 248) : Gc(59, 130, 246, 125), sel ? 1.8f : 1.0f);

            float textLeft = bx + S(11);
            wchar_t titleLine[160] = {};
            swprintf(titleLine, 160, L"#%zu  %ls", i + 1, c.name.c_str());
            g.DrawString(titleLine, -1, &fTiny,
                Gdiplus::RectF(textLeft, (float)(gm.v1Top + S(4)), std::max(8.0f, bw - S(24)), (float)S(16)), &sfLeft, &brText);
            wchar_t meta[48] = {};
            swprintf(meta, 48, L"%.1fs • %.1fx", outDur, c.speed);
            if (bw >= S(54)) {
                FillRoundRect(g, textLeft, (float)(gm.v1Top + gm.v1H - S(21)), std::min<float>(bw - S(24), (float)S(68)), (float)S(16), (float)S(4), Gc(12, 18, 32, 205));
                g.DrawString(meta, -1, &fTiny,
                    Gdiplus::RectF(textLeft + 3.0f, (float)(gm.v1Top + gm.v1H - S(21)), std::max(8.0f, bw - S(28)), (float)S(16)), &sfLeft, &brCyan);
            }

            // Always-visible L/R trim grip caps on V1 & linked edge highlights on A1
            const bool activeL = (isDraggingThis && studioDragMode_ == 2) ||
                                 (studioHoverClipIdx_ == static_cast<int>(i) && studioHoverClipSide_ < 0);
            const bool activeR = (isDraggingThis && studioDragMode_ == 3) ||
                                 (studioHoverClipIdx_ == static_cast<int>(i) && studioHoverClipSide_ > 0);
            if (studioFade_ && i > 0 && gapBeforeThis <= 0.08) {
                FillRoundRectGrad(g, bx - S(6), (float)(gm.v1Top + gm.v1H / 2 - S(8)), (float)S(12), (float)S(16), 4.0f,
                    Gc(59, 130, 246), Gc(124, 58, 237));
            }

            // A1 Clip Audio Waveform block directly underneath V1 (symmetrical Anlık Klip neon wave)
            const bool aMuted = (c.gameVolPct == 0 && (!c.hasMultiTrack || c.micVolPct == 0));
            FillRoundRectGrad(g, bx + 1.0f, (float)gm.a1Top, bw - 2.0f, (float)gm.a1H, (float)S(6),
                aMuted ? Gc(44, 18, 26) : (sel ? Gc(14, 56, 72) : Gc(12, 36, 48)),
                aMuted ? Gc(28, 12, 18) : (sel ? Gc(10, 38, 52) : Gc(10, 26, 36)));
            StrokeRoundRect(g, bx + 1.0f, (float)gm.a1Top, bw - 2.0f, (float)gm.a1H, (float)S(6),
                aMuted ? Gc(220, 38, 38) : (sel ? Gc(45, 212, 191) : Gc(28, 96, 114)), sel ? 1.5f : 1.0f);

            if (!aMuted && !c.wavePeaks.empty() && c.sourceDurSec > 0.1 && bw > S(14)) {
                int bars = std::max(2, static_cast<int>((bw - 8.0f) / 3.0f));
                double u0 = std::max(0.0, std::min(1.0, c.trimStartSec / c.sourceDurSec));
                double u1 = std::max(u0, std::min(1.0, c.trimEndSec / c.sourceDurSec));
                float gainScale = std::max(0.15f, std::min(1.8f,
                    static_cast<float>(c.hasMultiTrack ? std::max(c.gameVolPct, c.micVolPct) : c.gameVolPct) / 100.0f));
                Gdiplus::SolidBrush brWave(Gc(45, 212, 191, 205));
                float midY = static_cast<float>(gm.a1Top + gm.a1H / 2 + S(4));
                float maxHalf = static_cast<float>(gm.a1H - S(16)) * 0.5f;
                // Yalnızca görünen x aralığındaki çubuklar
                const int bFirst = std::max(0, static_cast<int>(std::floor((static_cast<float>(gm.hdrW) - (bx + 4.0f)) / 3.0f)) - 1);
                const int bLast = std::min(bars, static_cast<int>(std::ceil((static_cast<float>(cw) - (bx + 4.0f)) / 3.0f)) + 1);
                for (int b = bFirst; b < bLast; ++b) {
                    double frac = u0 + (u1 - u0) * (static_cast<double>(b) / bars);
                    size_t pidx = std::min(c.wavePeaks.size() - 1, static_cast<size_t>(frac * c.wavePeaks.size()));
                    float amp = std::min(1.0f, c.wavePeaks[pidx] * gainScale);
                    float hh = std::max(1.5f, amp * maxHalf);
                    g.FillRectangle(&brWave, bx + 4.0f + b * 3.0f, midY - hh, 2.0f, hh * 2.0f);
                }
            }
            wchar_t albl[32] = {};
            if (aMuted) swprintf(albl, 32, L"Ses Kapalı");
            else if (c.hasMultiTrack) swprintf(albl, 32, L"Oyun %%%d • Mic %%%d", c.gameVolPct, c.micVolPct);
            else swprintf(albl, 32, L"Klip Sesi %%%d", c.gameVolPct);
            g.DrawString(albl, -1, &fTiny,
                Gdiplus::RectF(bx + S(9), (float)(gm.a1Top + 2), std::max(8.0f, bw - S(18)), (float)S(15)), &sfLeft, &brText);

            if (bw >= S(16)) {
                auto drawV1Grip = [&](float gx, float gw, bool bright) {
                    Gdiplus::Color col = bright ? Gc(186, 230, 253)
                        : (sel ? Gc(56, 189, 248, 225) : Gc(148, 163, 184, 130));
                    FillRoundRect(g, gx, (float)(gm.v1Top + S(4)), gw, (float)(gm.v1H - S(8)), 2.5f, col);
                    if (bright || sel) {
                        float mxLine = gx + gw * 0.5f;
                        Gdiplus::Pen pNotch(Gc(12, 24, 48, 225), 1.4f);
                        g.DrawLine(&pNotch, mxLine, (float)(gm.v1Top + gm.v1H / 2 - S(7)),
                            mxLine, (float)(gm.v1Top + gm.v1H / 2 + S(7)));
                    }
                };
                float gwl = activeL ? (float)S(8) : (sel ? (float)S(6) : (float)S(4));
                float gwr = activeR ? (float)S(8) : (sel ? (float)S(6) : (float)S(4));
                drawV1Grip(bx + 2.0f, gwl, activeL);
                drawV1Grip(bx + bw - 2.0f - gwr, gwr, activeR);
                if (activeL || sel) {
                    FillRoundRect(g, bx + 2.0f, (float)(gm.a1Top + S(4)), gwl * 0.7f, (float)(gm.a1H - S(8)), 2.0f,
                        activeL ? Gc(186, 230, 253) : Gc(45, 212, 191, 175));
                }
                if (activeR || sel) {
                    FillRoundRect(g, bx + bw - 2.0f - gwr * 0.7f, (float)(gm.a1Top + S(4)), gwr * 0.7f, (float)(gm.a1H - S(8)), 2.0f,
                        activeR ? Gc(186, 230, 253) : Gc(45, 212, 191, 175));
                }
            }
        }

        // Timeline Placed Transition / Impact Markers on top band of V1
        for (size_t i = 0; i < studioTransitions_.size(); ++i) {
            const auto& fx = studioTransitions_[i];
            const auto& fp = GetFxPreset(fx.type);
            double s0 = std::max(0.0, fx.timelineSec - fx.durationSec * 0.5);
            double s1 = fx.timelineSec + fx.durationSec * 0.5;
            float sx0 = secToX(s0);
            float sx1 = secToX(s1);
            float cx = secToX(fx.timelineSec);
            float spanW = std::max(6.0f, sx1 - sx0);
            const bool selFx = (studioSelFx_ == static_cast<int>(i));
            const bool hovFx = (studioHoverFxIdx_ == static_cast<int>(i)) ||
                               (studioDragMode_ == 11 && studioDragIdx_ == static_cast<int>(i));

            FillRoundRect(g, sx0, (float)(gm.v1Top + S(1)), spanW, (float)S(18), 4.0f,
                Gc(fp.r, fp.g, fp.b, selFx || hovFx ? 95 : 52));
            StrokeRoundRect(g, sx0, (float)(gm.v1Top + S(1)), spanW, (float)S(18), 4.0f,
                Gc(fp.r, fp.g, fp.b, selFx || hovFx ? 235 : 140), selFx ? 1.5f : 1.0f);

            float pillW = std::max<float>((float)S(60), spanW);
            float px = cx - pillW * 0.5f;
            FillRoundRectGrad(g, px, (float)(gm.v1Top + S(1)), pillW, (float)S(17), (float)S(5),
                Gc(selFx || hovFx ? std::min(255, fp.r + 35) : fp.r,
                   selFx || hovFx ? std::min(255, fp.g + 35) : fp.g,
                   selFx || hovFx ? std::min(255, fp.b + 35) : fp.b, 230),
                Gc(fp.r / 2, fp.g / 2, fp.b / 2, 230));
            StrokeRoundRect(g, px, (float)(gm.v1Top + S(1)), pillW, (float)S(17), (float)S(5),
                selFx ? Gc(248, 250, 252) : Gc(fp.r, fp.g, fp.b), selFx ? 1.5f : 1.0f);
            std::wstring pillLbl = std::wstring(fp.glyph) + L" " + fp.shortName;
            g.DrawString(pillLbl.c_str(), -1, &fTiny,
                Gdiplus::RectF(px + 2.0f, (float)(gm.v1Top + S(1)), pillW - 4.0f, (float)S(17)), &sfCenter, &brText);

            if (studioDragMode_ == 11 && studioDragIdx_ == static_cast<int>(i)) {
                hasTrimBadge = true;
                trimBadgeX = cx;
                trimBadgeTrackY = gm.v1Top;
                wchar_t fxtxt[80] = {};
                swprintf(fxtxt, 80, L"%ls %ls @ %ls", fp.glyph, fp.title, FormatSecTenths(fx.timelineSec).c_str());
                trimBadgeText = fxtxt;
            }
        }

        // Timeline Placed Timed Frame Scale Bars on bottom strip of V1
        for (size_t i = 0; i < studioFrames_.size(); ++i) {
            const auto& fr = studioFrames_[i];
            if (fr.scale >= 0.995) continue;
            float bx = secToX(fr.startSec);
            float bxR = secToX(fr.endSec);
            float bw = std::max<float>((float)S(18), bxR - bx);
            float by = static_cast<float>(gm.v1Top + gm.v1H - S(16));
            float bh = static_cast<float>(S(15));
            const bool selF = (studioSelFrame_ == static_cast<int>(i));
            const bool hovF = (studioHoverFrameIdx_ == static_cast<int>(i)) ||
                              ((studioDragMode_ == 13 || studioDragMode_ == 14 || studioDragMode_ == 15) && studioDragIdx_ == static_cast<int>(i));

            FillRoundRectGrad(g, bx, by, bw, bh, 4.0f,
                Gc(selF || hovF ? 245 : 180, selF || hovF ? 158 : 110, 11, 225),
                Gc(120, 62, 12, 225));
            StrokeRoundRect(g, bx, by, bw, bh, 4.0f,
                selF ? Gc(254, 243, 199) : Gc(251, 191, 36), selF ? 1.5f : 1.0f);

            const bool actL = (studioHoverFrameIdx_ == static_cast<int>(i) && studioHoverFrameSide_ < 0) ||
                              (studioDragMode_ == 13 && studioDragIdx_ == static_cast<int>(i));
            const bool actR = (studioHoverFrameIdx_ == static_cast<int>(i) && studioHoverFrameSide_ > 0) ||
                              (studioDragMode_ == 14 && studioDragIdx_ == static_cast<int>(i));
            FillRoundRect(g, bx + 1.5f, by + 2.0f, (float)S(actL ? 6 : 4), bh - 4.0f, 1.5f,
                actL ? Gc(255, 255, 255) : Gc(253, 224, 71));
            FillRoundRect(g, bx + bw - 1.5f - (float)S(actR ? 6 : 4), by + 2.0f, (float)S(actR ? 6 : 4), bh - 4.0f, 1.5f,
                actR ? Gc(255, 255, 255) : Gc(253, 224, 71));

            if (bw >= S(46)) {
                wchar_t flbl[48] = {};
                swprintf(flbl, 48, L"⬓ %%%d Çerçeve", static_cast<int>(std::lround(fr.scale * 100.0)));
                g.DrawString(flbl, -1, &fTiny, Gdiplus::RectF(bx + S(7), by, bw - S(14), bh), &sfCenter, &brText);
            }
            if ((studioDragMode_ == 13 || studioDragMode_ == 14 || studioDragMode_ == 15) && studioDragIdx_ == static_cast<int>(i)) {
                hasTrimBadge = true;
                trimBadgeX = (studioDragMode_ == 14) ? (bx + bw) : bx;
                trimBadgeTrackY = gm.v1Top;
                wchar_t frb[80] = {};
                swprintf(frb, 80, L"Çerçeve: %ls - %ls (%.1fs)",
                    FormatSecTenths(fr.startSec).c_str(), FormatSecTenths(fr.endSec).c_str(), fr.endSec - fr.startSec);
                trimBadgeText = frb;
            }
        }

        // M1 Music / MP3 blocks placed anywhere along timeline
        if (studioMusic_.empty()) {
            g.DrawString(L"Müzik yok — Soldaki '+ MP3 Ekle'ye basın, ekledikten sonra müzik şeridini istediğiniz saniyeye sürükleyin",
                -1, &fTiny,
                Gdiplus::RectF((float)(gm.tlViewRc.left + S(12)), (float)gm.m1Top,
                    (float)std::max(S(200), static_cast<int>(gm.tlViewRc.right - gm.tlViewRc.left) - S(24)), (float)gm.m1H),
                &sfLeft, &brMuted);
        } else {
            for (size_t i = 0; i < studioMusic_.size(); ++i) {
                const auto& m = studioMusic_[i];
                float bx = secToX(m.timelineStartSec);
                float bw = std::max<float>((float)S(20), static_cast<float>(m.durationSec * studioPxPerSec_));
                bool sel = (studioSelMusic_ == static_cast<int>(i));

                FillRoundRectGrad(g, bx + 1.0f, (float)gm.m1Top, bw - 2.0f, (float)gm.m1H, (float)S(6),
                    sel ? Gc(109, 40, 217) : Gc(68, 28, 134),
                    sel ? Gc(76, 29, 149) : Gc(42, 18, 86));
                StrokeRoundRect(g, bx + 1.0f, (float)gm.m1Top, bw - 2.0f, (float)gm.m1H, (float)S(6),
                    sel ? Gc(216, 180, 254) : Gc(139, 92, 246), sel ? 1.8f : 1.0f);

                if (!m.wavePeaks.empty() && m.sourceDurSec > 0.1 && bw > S(14) && m.volPct > 0) {
                    int bars = std::max(2, static_cast<int>((bw - 8.0f) / 3.0f));
                    double u0 = std::max(0.0, std::min(1.0, m.trimStartSec / m.sourceDurSec));
                    double u1 = std::max(u0, std::min(1.0, (m.trimStartSec + m.durationSec) / m.sourceDurSec));
                    float gScale = std::max(0.15f, std::min(1.8f, static_cast<float>(m.volPct) / 100.0f));
                    Gdiplus::SolidBrush brMw(Gc(224, 195, 255, 200));
                    float midY = static_cast<float>(gm.m1Top + gm.m1H / 2 + S(4));
                    float maxHalf = static_cast<float>(gm.m1H - S(16)) * 0.5f;
                    // Yalnızca görünen x aralığındaki çubuklar
                    const int bFirst = std::max(0, static_cast<int>(std::floor((static_cast<float>(gm.hdrW) - (bx + 4.0f)) / 3.0f)) - 1);
                    const int bLast = std::min(bars, static_cast<int>(std::ceil((static_cast<float>(cw) - (bx + 4.0f)) / 3.0f)) + 1);
                    for (int b = bFirst; b < bLast; ++b) {
                        double frac = u0 + (u1 - u0) * (static_cast<double>(b) / bars);
                        size_t pidx = std::min(m.wavePeaks.size() - 1, static_cast<size_t>(frac * m.wavePeaks.size()));
                        float amp = std::min(1.0f, m.wavePeaks[pidx] * gScale);
                        float hh = std::max(1.5f, amp * maxHalf);
                        g.FillRectangle(&brMw, bx + 4.0f + b * 3.0f, midY - hh, 2.0f, hh * 2.0f);
                    }
                }
                // Draw subtle fade-in / fade-out slopes on corners
                if (bw >= S(36)) {
                    Gdiplus::Pen pFade(Gc(243, 232, 255, 190), 1.4f);
                    float fW = std::min<float>(bw * 0.18f, (float)S(18));
                    if (m.fadeIn)  g.DrawLine(&pFade, bx + 3.0f, (float)(gm.m1Top + gm.m1H - 3), bx + 3.0f + fW, (float)(gm.m1Top + S(14)));
                    if (m.fadeOut) g.DrawLine(&pFade, bx + bw - 3.0f - fW, (float)(gm.m1Top + S(14)), bx + bw - 3.0f, (float)(gm.m1Top + gm.m1H - 3));
                }
                const bool dragThisM = ((studioDragMode_ == 5 || studioDragMode_ == 6) && studioDragIdx_ == static_cast<int>(i));
                const bool activeML = (dragThisM && studioDragMode_ == 5) ||
                                      (studioHoverMusicIdx_ == static_cast<int>(i) && studioHoverMusicSide_ < 0);
                const bool activeMR = (dragThisM && studioDragMode_ == 6) ||
                                      (studioHoverMusicIdx_ == static_cast<int>(i) && studioHoverMusicSide_ > 0);
                if (bw >= S(16)) {
                    float mgl = activeML ? (float)S(7) : (sel ? (float)S(6) : (float)S(4));
                    float mgr = activeMR ? (float)S(7) : (sel ? (float)S(6) : (float)S(4));
                    FillRoundRect(g, bx + 2.0f, (float)(gm.m1Top + S(5)), mgl, (float)(gm.m1H - S(10)), 2.5f,
                        activeML ? Gc(250, 245, 255) : (sel ? Gc(233, 213, 255) : Gc(196, 181, 253, 130)));
                    FillRoundRect(g, bx + bw - 2.0f - mgr, (float)(gm.m1Top + S(5)), mgr, (float)(gm.m1H - S(10)), 2.5f,
                        activeMR ? Gc(250, 245, 255) : (sel ? Gc(233, 213, 255) : Gc(196, 181, 253, 130)));
                }
                if (dragThisM) {
                    hasTrimBadge = true;
                    trimBadgeX = (studioDragMode_ == 5) ? bx : (bx + bw);
                    trimBadgeTrackY = gm.m1Top;
                    wchar_t mtxt[64] = {};
                    swprintf(mtxt, 64, L"Müzik Süre: %.1fs", m.durationSec);
                    trimBadgeText = mtxt;
                }
                wchar_t mlbl[160] = {};
                swprintf(mlbl, 160, L"♪ %ls (@%.1fs • %%%d)", m.name.c_str(), m.timelineStartSec, m.volPct);
                g.DrawString(mlbl, -1, &fTiny,
                    Gdiplus::RectF(bx + S(9), (float)(gm.m1Top + 2), std::max(8.0f, bw - S(18)), (float)S(16)), &sfLeft, &brText);
            }
        }

        g.ResetClip();
        if (maxScroll > 0.05) {
            double visSecView = std::max(1.0, static_cast<double>(gm.tlViewRc.right - gm.tlViewRc.left) / studioPxPerSec_);
            double totalTrackSec = std::max(totalDur + 4.0, studioTimelineScrollSec_ + visSecView);
            float trackW = static_cast<float>(gm.tlViewRc.right - gm.tlViewRc.left);
            float thumbW = std::max<float>((float)S(28), trackW * static_cast<float>(visSecView / totalTrackSec));
            float thumbX = static_cast<float>(gm.tlViewRc.left) +
                (trackW - thumbW) * static_cast<float>(studioTimelineScrollSec_ / maxScroll);
            FillRoundRect(g, (float)gm.tlViewRc.left, (float)(ch - S(5)), trackW, (float)S(3), 1.5f, Gc(30, 38, 56, 150));
            FillRoundRect(g, thumbX, (float)(ch - S(5)), thumbW, (float)S(3), 1.5f, Gc(56, 189, 248, 190));
        }
        if (hasTrimBadge && !trimBadgeText.empty()) {
            float pillW = (trimBadgeText.size() > 20) ? (float)S(186) : (float)S(148);
            float pillH = (float)S(20);
            float px = std::max<float>((float)gm.hdrW + 4.0f, std::min<float>((float)(cw - pillW - S(8)), trimBadgeX - pillW * 0.5f));
            float py = (float)(trimBadgeTrackY - S(22));
            FillRoundRect(g, px, py, pillW, pillH, 5.0f, Gc(12, 18, 34, 242));
            StrokeRoundRect(g, px, py, pillW, pillH, 5.0f, Gc(56, 189, 248), 1.2f);
            g.DrawString(trimBadgeText.c_str(), -1, &fTiny, Gdiplus::RectF(px, py, pillW, pillH), &sfCenter, &brCyan);
        }
    }
    }

    studioLayerButtons_ = customButtons_;
    studioLayerValid_ = true;
    BitBlt(dstDc, 0, 0, cw, ch, studioLayerDc_, 0, 0, SRCCOPY);
    drawPlayheadOverlay(dstDc);
}

bool MainWindow::OnStudioLButtonDown(int mx, int my) {
    if (!studioOpen_ || activeTab_ != 1) return false;
    studioLayerValid_ = false;
    studioPlayheadFastTick_ = false;
    RECT cli{}; GetClientRect(hwnd_, &cli);
    const StudioGeometry gm = CalcStudioGeom(cli.right, cli.bottom, static_cast<int>(dpi_));

    int bid = HitTestCustomButton(mx, my);
    if (bid != 0) {
        pressedBtnId_ = bid;
        SetCapture(hwnd_);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return true;
    }

    if (trimBusy_) return true;

    // 1. Tool bar volume sliders
    bool hasMusSel = (studioSelMusic_ >= 0 && studioSelMusic_ < static_cast<int>(studioMusic_.size()));
    bool hasClipSel = (studioSelClip_ >= 0 && studioSelClip_ < static_cast<int>(studioClips_.size()));
    bool hasOvrSel = (studioSelOverlay_ >= 0 && studioSelOverlay_ < static_cast<int>(studioOverlayClips_.size()));
    bool hasFxSel = (studioSelFx_ >= 0 && studioSelFx_ < static_cast<int>(studioTransitions_.size()));
    bool hasFrmSel = (studioSelFrame_ >= 0 && studioSelFrame_ < static_cast<int>(studioFrames_.size()));
    if (!hasFrmSel && !hasFxSel && hasMusSel && mx >= gm.musSlRc.left - S(4) && mx <= gm.musSlRc.right + S(4) && my >= gm.musSlRc.top - S(4) && my <= gm.musSlRc.bottom + S(4)) {
        studioDragMode_ = 9;
        SetCapture(hwnd_);
        double r = std::max(0.0, std::min(1.0, static_cast<double>(mx - gm.musSlRc.left) / std::max(1L, gm.musSlRc.right - gm.musSlRc.left)));
        studioMusic_[static_cast<size_t>(studioSelMusic_)].volPct = static_cast<int>(std::lround(r * 200.0));
        SyncStudioMediaState(false);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return true;
    }
    if (!hasFrmSel && !hasFxSel && !hasMusSel && (hasOvrSel || hasClipSel || !studioClips_.empty() || !studioOverlayClips_.empty())) {
        const bool isOvAudio = hasOvrSel || (!hasClipSel && studioClips_.empty() && !studioOverlayClips_.empty());
        int ci = isOvAudio ? (hasOvrSel ? studioSelOverlay_ : 0) : (hasClipSel ? studioSelClip_ : 0);
        auto& targetVec = isOvAudio ? studioOverlayClips_ : studioClips_;
        if (mx >= gm.gameSlRc.left - S(4) && mx <= gm.gameSlRc.right + S(4) && my >= gm.gameSlRc.top - S(4) && my <= gm.gameSlRc.bottom + S(4)) {
            if (isOvAudio) { studioSelOverlay_ = ci; studioSelClip_ = -1; }
            else { studioSelClip_ = ci; studioSelOverlay_ = -1; }
            studioDragMode_ = 7;
            studioDragIdx_ = ci;
            studioDragOrigA_ = isOvAudio ? 1.0 : 0.0;
            SetCapture(hwnd_);
            double r = std::max(0.0, std::min(1.0, static_cast<double>(mx - gm.gameSlRc.left) / std::max(1L, gm.gameSlRc.right - gm.gameSlRc.left)));
            targetVec[static_cast<size_t>(ci)].gameVolPct = static_cast<int>(std::lround(r * 200.0));
            SyncStudioMediaState(false);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return true;
        }
        if (targetVec[static_cast<size_t>(ci)].hasMultiTrack &&
            mx >= gm.micSlRc.left - S(4) && mx <= gm.micSlRc.right + S(4) && my >= gm.micSlRc.top - S(4) && my <= gm.micSlRc.bottom + S(4)) {
            if (isOvAudio) { studioSelOverlay_ = ci; studioSelClip_ = -1; }
            else { studioSelClip_ = ci; studioSelOverlay_ = -1; }
            studioDragMode_ = 8;
            studioDragIdx_ = ci;
            studioDragOrigA_ = isOvAudio ? 1.0 : 0.0;
            SetCapture(hwnd_);
            double r = std::max(0.0, std::min(1.0, static_cast<double>(mx - gm.micSlRc.left) / std::max(1L, gm.micSlRc.right - gm.micSlRc.left)));
            targetVec[static_cast<size_t>(ci)].micVolPct = static_cast<int>(std::lround(r * 200.0));
            SyncStudioMediaState(false);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return true;
        }
    }

    // 1b. Preview Stage corner resize / shrunk frame / V2 PiP move handles
    if (mx >= gm.leftW && my >= gm.topH && my < gm.toolY) {
        int stH = StudioHitTestStageHandle(mx, my, cli.right, cli.bottom);
        if (stH >= 101 && stH <= 105) {
            int ovIdx = -1; double ovLoc = 0.0, ovStart = 0.0;
            if (MapTimelineToOverlayClip(studioPlayheadSec_, ovIdx, ovLoc, ovStart) && ovIdx >= 0) {
                const auto& ov = studioOverlayClips_[static_cast<size_t>(ovIdx)];
                studioSelOverlay_ = ovIdx;
                studioSelClip_ = -1;
                studioSelMusic_ = -1;
                studioSelFx_ = -1;
                studioSelFrame_ = -1;
                studioDragIdx_ = ovIdx;
                studioDragMode_ = 16;
                studioDragStartX_ = mx;
                studioDragStartY_ = my;
                studioDragOrigA_ = ov.pipScale;
                studioDragOrigB_ = ov.pipCenterX;
                studioDragOrigC_ = ov.pipCenterY;
                studioDragOrigD_ = static_cast<double>(stH);
                studioStageBodyDragged_ = false;
                if (stH != 105 && studioPlaying_) {
                    studioPlaying_ = false;
                    if (studioPlayer_) studioPlayer_->Pause();
                    if (studioMicPlayer_) studioMicPlayer_->Pause();
                    if (studioOverlayPlayer_) studioOverlayPlayer_->Pause();
                    if (studioMusicPlayer_) studioMusicPlayer_->Pause();
                    studioGapLastTickMs_ = 0;
                }
                SetCapture(hwnd_);
                InvalidateRect(hwnd_, nullptr, FALSE);
                return true;
            }
        } else if (stH != 0) {
            int cIdx = -1; double cLoc = 0.0, cStart = 0.0;
            if (MapTimelineToClip(studioPlayheadSec_, cIdx, cLoc, cStart) && cIdx >= 0) {
                int fIdx = -1;
                ResolveFrameAt(studioFrames_, studioPlayheadSec_, &fIdx);
                if (fIdx < 0) {
                    const auto& clip = studioClips_[static_cast<size_t>(cIdx)];
                    double cs = std::max(0.0, clip.timelineStartSec);
                    double ce = cs + ClipOutDur(clip);
                    for (const auto& existing : studioFrames_) {
                        if (existing.endSec <= studioPlayheadSec_ && existing.endSec > cs) cs = existing.endSec;
                        if (existing.startSec >= studioPlayheadSec_ && existing.startSec < ce) ce = existing.startSec;
                    }
                    if (ce - cs < 0.25) {
                        cs = std::max(0.0, studioPlayheadSec_ - 0.5);
                        ce = std::max(cs + 0.5, studioPlayheadSec_ + 0.5);
                    }
                    MontageFrameSpec nf;
                    nf.startSec = cs;
                    nf.endSec = ce;
                    nf.centerX = 0.5;
                    nf.centerY = 0.5;
                    nf.scale = 1.0;
                    studioFrames_.push_back(nf);
                    fIdx = static_cast<int>(studioFrames_.size()) - 1;
                }
                const auto& fr = studioFrames_[static_cast<size_t>(fIdx)];
                studioSelFrame_ = fIdx;
                studioSelClip_ = -1;
                studioSelOverlay_ = -1;
                studioSelMusic_ = -1;
                studioSelFx_ = -1;
                studioDragIdx_ = fIdx;
                studioDragMode_ = 12;
                studioDragStartX_ = mx;
                studioDragStartY_ = my;
                studioDragOrigA_ = fr.scale;
                studioDragOrigB_ = fr.centerX;
                studioDragOrigC_ = fr.centerY;
                studioDragOrigD_ = static_cast<double>(stH);
                studioStageBodyDragged_ = false;
                if (stH != 5 && studioPlaying_) {
                    studioPlaying_ = false;
                    if (studioPlayer_) studioPlayer_->Pause();
                    if (studioMicPlayer_) studioMicPlayer_->Pause();
                    if (studioOverlayPlayer_) studioOverlayPlayer_->Pause();
                    if (studioMusicPlayer_) studioMusicPlayer_->Pause();
                    studioGapLastTickMs_ = 0;
                }
                SetCapture(hwnd_);
                InvalidateRect(hwnd_, nullptr, FALSE);
                return true;
            }
        }
    }

    // 2. Timeline tracks & ruler hit-testing (generous left-margin tolerance for edge handle at 0:00)
    if (mx >= gm.tlViewRc.left - S(10) && my >= gm.timelineTop) {
        auto xToSec = [&](int x) {
            return std::max(0.0, studioTimelineScrollSec_ + static_cast<double>(x - gm.tlViewRc.left) / studioPxPerSec_);
        };
        auto secToX = [&](double s) {
            return static_cast<int>(std::lround(gm.tlViewRc.left + (s - studioTimelineScrollSec_) * studioPxPerSec_));
        };

        int fxHit = StudioHitTestTransition(mx, my, cli.right, cli.bottom);
        if (fxHit >= 0 && fxHit < static_cast<int>(studioTransitions_.size())) {
            studioSelFx_ = fxHit;
            studioSelClip_ = -1;
            studioSelOverlay_ = -1;
            studioSelMusic_ = -1;
            studioSelFrame_ = -1;
            studioDragIdx_ = fxHit;
            studioDragStartX_ = mx;
            studioDragOrigA_ = studioTransitions_[static_cast<size_t>(fxHit)].timelineSec;
            studioDragMode_ = 11;
            SetCapture(hwnd_);
            SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
            InvalidateRect(hwnd_, nullptr, FALSE);
            return true;
        }

        int fBarIdx = -1, fBarSide = 0;
        if (StudioHitTestFrameBar(mx, my, cli.right, cli.bottom, fBarIdx, fBarSide) &&
            fBarIdx >= 0 && fBarIdx < static_cast<int>(studioFrames_.size())) {
            const auto& fr = studioFrames_[static_cast<size_t>(fBarIdx)];
            studioSelFrame_ = fBarIdx;
            studioSelClip_ = -1;
            studioSelOverlay_ = -1;
            studioSelMusic_ = -1;
            studioSelFx_ = -1;
            studioDragIdx_ = fBarIdx;
            studioDragStartX_ = mx;
            studioDragOrigA_ = fr.startSec;
            studioDragOrigB_ = fr.endSec;
            studioDragOrigC_ = fr.endSec - fr.startSec;
            studioDragMode_ = (fBarSide < 0) ? 13 : (fBarSide > 0 ? 14 : 15);
            SetCapture(hwnd_);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return true;
        }

        int hKind = 0, hIdx = -1, hSide = 0;
        double hAcc = 0.0;
        if (StudioHitTestTrimEdge(mx, my, cli.right, cli.bottom, hKind, hIdx, hSide, hAcc)) {
            if (hKind == 1 && hIdx >= 0 && hIdx < static_cast<int>(studioClips_.size())) {
                const auto& c = studioClips_[static_cast<size_t>(hIdx)];
                double outDur = ClipOutDur(c);
                studioDragOrigStarts_.clear();
                for (const auto& sc : studioClips_) studioDragOrigStarts_.push_back(std::max(0.0, sc.timelineStartSec));
                studioSelClip_ = hIdx;
                studioSelOverlay_ = -1;
                studioSelMusic_ = -1;
                studioSelFx_ = -1;
                studioSelFrame_ = -1;
                studioDragMode_ = (hSide < 0) ? 2 : 3;
                studioDragIdx_ = hIdx;
                studioDragStartX_ = mx;
                studioDragOrigA_ = (hSide < 0) ? c.trimStartSec : c.trimEndSec;
                studioDragOrigB_ = hAcc;
                studioDragOrigC_ = outDur;
                studioClipDragged_ = false;
                studioPlaying_ = false;
                studioGapLastTickMs_ = 0;
                studioPlayheadSec_ = (hSide < 0) ? hAcc : (hAcc + std::max(0.02, outDur - 0.04));
                SetCapture(hwnd_);
                SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
                SyncStudioMediaState(true);
                InvalidateRect(hwnd_, nullptr, FALSE);
                return true;
            }
            if (hKind == 3 && hIdx >= 0 && hIdx < static_cast<int>(studioOverlayClips_.size())) {
                const auto& ov = studioOverlayClips_[static_cast<size_t>(hIdx)];
                double outDur = ClipOutDur(ov);
                double oStart = std::max(0.0, ov.timelineStartSec);
                studioSelOverlay_ = hIdx;
                studioSelClip_ = -1;
                studioSelMusic_ = -1;
                studioSelFx_ = -1;
                studioSelFrame_ = -1;
                studioDragMode_ = (hSide < 0) ? 17 : 18;
                studioDragIdx_ = hIdx;
                studioDragStartX_ = mx;
                studioDragOrigA_ = (hSide < 0) ? ov.trimStartSec : ov.trimEndSec;
                studioDragOrigB_ = oStart;
                studioDragOrigC_ = outDur;
                studioClipDragged_ = false;
                studioPlaying_ = false;
                studioGapLastTickMs_ = 0;
                studioPlayheadSec_ = (hSide < 0) ? oStart : (oStart + std::max(0.02, outDur - 0.04));
                SetCapture(hwnd_);
                SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
                SyncStudioMediaState(true);
                InvalidateRect(hwnd_, nullptr, FALSE);
                return true;
            }
            if (hKind == 2 && hIdx >= 0 && hIdx < static_cast<int>(studioMusic_.size())) {
                const auto& m = studioMusic_[static_cast<size_t>(hIdx)];
                studioSelMusic_ = hIdx;
                studioSelClip_ = -1;
                studioSelOverlay_ = -1;
                studioSelFx_ = -1;
                studioSelFrame_ = -1;
                studioDragIdx_ = hIdx;
                studioDragStartX_ = mx;
                studioDragOrigA_ = m.timelineStartSec;
                studioDragOrigB_ = m.durationSec;
                studioDragOrigC_ = m.trimStartSec;
                studioDragMode_ = (hSide < 0) ? 5 : 6;
                SetCapture(hwnd_);
                SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
                InvalidateRect(hwnd_, nullptr, FALSE);
                return true;
            }
        }

        if (my <= gm.timelineTop + gm.rulerH) {
            studioDragMode_ = 1;
            studioDragWasPlaying_ = studioPlaying_;
            studioPlaying_ = false;
            SetCapture(hwnd_);
            StudioSeekTimeline(xToSec(mx), false);
            return true;
        }

        // Check V2 overlay clip body selection + free horizontal placement (or click to seek)
        if (my >= gm.v2Top && my <= gm.v2Top + gm.v2H) {
            for (size_t i = 0; i < studioOverlayClips_.size(); ++i) {
                const auto& ov = studioOverlayClips_[i];
                double cStart = std::max(0.0, ov.timelineStartSec);
                double outDur = ClipOutDur(ov);
                int x0 = secToX(cStart);
                int x1 = secToX(cStart + outDur);
                int visX1 = std::max(x0 + S(16), x1);
                if (mx >= x0 && mx <= visX1) {
                    studioSelOverlay_ = static_cast<int>(i);
                    studioSelClip_ = -1;
                    studioSelMusic_ = -1;
                    studioSelFx_ = -1;
                    studioSelFrame_ = -1;
                    studioDragIdx_ = static_cast<int>(i);
                    studioDragStartX_ = mx;
                    studioDragOrigA_ = cStart;
                    studioDragOrigB_ = xToSec(mx);
                    studioDragOrigC_ = outDur;
                    studioClipDragged_ = false;
                    studioDragMode_ = 19;
                    SetCapture(hwnd_);
                    InvalidateRect(hwnd_, nullptr, FALSE);
                    return true;
                }
            }
        }

        // Check V1 & A1 clip body selection + press-and-drag horizontal placement (or click to seek)
        if (my >= gm.v1Top && my <= gm.a1Top + gm.a1H) {
            for (size_t i = 0; i < studioClips_.size(); ++i) {
                const auto& c = studioClips_[i];
                double cStart = std::max(0.0, c.timelineStartSec);
                double outDur = ClipOutDur(c);
                int x0 = secToX(cStart);
                int x1 = secToX(cStart + outDur);
                int visX1 = std::max(x0 + S(16), x1);
                if (mx >= x0 && mx <= visX1) {
                    studioSelClip_ = static_cast<int>(i);
                    studioSelOverlay_ = -1;
                    studioSelMusic_ = -1;
                    studioSelFx_ = -1;
                    studioSelFrame_ = -1;
                    studioDragIdx_ = static_cast<int>(i);
                    studioDragStartX_ = mx;
                    studioDragOrigA_ = cStart;
                    studioDragOrigB_ = xToSec(mx);
                    studioDragOrigC_ = outDur;
                    studioClipDragged_ = false;
                    studioDragOrigStarts_.clear();
                    for (const auto& sc : studioClips_) studioDragOrigStarts_.push_back(std::max(0.0, sc.timelineStartSec));
                    studioDragMode_ = 10;
                    SetCapture(hwnd_);
                    InvalidateRect(hwnd_, nullptr, FALSE);
                    return true;
                }
            }
        }

        // Check M1 music body (horizontal drag)
        if (my >= gm.m1Top && my <= gm.m1Top + gm.m1H) {
            for (size_t i = 0; i < studioMusic_.size(); ++i) {
                const auto& m = studioMusic_[i];
                int x0 = secToX(m.timelineStartSec);
                int x1 = secToX(m.timelineStartSec + m.durationSec);
                if (mx >= x0 - S(2) && mx <= x1 + S(2)) {
                    studioSelMusic_ = static_cast<int>(i);
                    studioSelClip_ = -1;
                    studioSelOverlay_ = -1;
                    studioSelFx_ = -1;
                    studioSelFrame_ = -1;
                    studioDragIdx_ = static_cast<int>(i);
                    studioDragStartX_ = mx;
                    studioDragOrigA_ = m.timelineStartSec;
                    studioDragOrigB_ = m.durationSec;
                    studioDragOrigC_ = m.trimStartSec;
                    studioDragMode_ = 4;
                    SetCapture(hwnd_);
                    InvalidateRect(hwnd_, nullptr, FALSE);
                    return true;
                }
            }
        }

        // Clicking empty timeline moves playhead
        studioDragMode_ = 1;
        SetCapture(hwnd_);
        StudioSeekTimeline(xToSec(mx), false);
        return true;
    }

    // 3. Clicking a row in left panel (Clips append / Effects place at playhead)
    if (mx >= S(10) && mx <= gm.leftW - S(10) && my >= gm.topH + S(48) && my < gm.timelineTop) {
        if (studioLeftTab_ == 0) {
            int vi = (my - (gm.topH + S(48))) / S(52);
            int ci = studioLibScroll_ + vi;
            if (ci >= 0 && ci < static_cast<int>(clips_.size())) {
                StudioAddClipFromLibrary(static_cast<size_t>(ci));
                return true;
            }
        } else if (studioLeftTab_ == 2 && my >= gm.topH + S(100)) {
            int fi = (my - (gm.topH + S(100))) / S(52);
            if (fi >= 0 && fi < kNumStudioFxPresets) {
                StudioAddTransition(kStudioFxPresets[fi].type);
                return true;
            }
        }
    }
    return true;
}

bool MainWindow::OnStudioMouseMove(int mx, int my) {
    if (!studioOpen_ || activeTab_ != 1) return false;
    RECT cli{}; GetClientRect(hwnd_, &cli);
    if (studioDragMode_ == 0) {
        int newStageCorner = StudioHitTestStageHandle(mx, my, cli.right, cli.bottom);
        int newFxHov = (newStageCorner == 0) ? StudioHitTestTransition(mx, my, cli.right, cli.bottom) : -1;
        int newFrmIdx = -1, newFrmSide = 0;
        if (newStageCorner == 0 && newFxHov < 0) {
            StudioHitTestFrameBar(mx, my, cli.right, cli.bottom, newFrmIdx, newFrmSide);
        }
        int hKind = 0, hIdx = -1, hSide = 0;
        double dummyAcc = 0.0;
        if (newStageCorner == 0 && newFxHov < 0 && newFrmIdx < 0) {
            StudioHitTestTrimEdge(mx, my, cli.right, cli.bottom, hKind, hIdx, hSide, dummyAcc);
        }
        int newCIdx = (hKind == 1) ? hIdx : -1;
        int newCSide = (hKind == 1) ? hSide : 0;
        int newMIdx = (hKind == 2) ? hIdx : -1;
        int newMSide = (hKind == 2) ? hSide : 0;
        int newOIdx = (hKind == 3) ? hIdx : -1;
        int newOSide = (hKind == 3) ? hSide : 0;
        if (newCIdx != studioHoverClipIdx_ || newCSide != studioHoverClipSide_ ||
            newMIdx != studioHoverMusicIdx_ || newMSide != studioHoverMusicSide_ ||
            newOIdx != studioHoverOverlayIdx_ || newOSide != studioHoverOverlaySide_ ||
            newFxHov != studioHoverFxIdx_ || newFrmIdx != studioHoverFrameIdx_ ||
            newFrmSide != studioHoverFrameSide_ || newStageCorner != studioHoverStageCorner_) {
            studioHoverClipIdx_ = newCIdx;
            studioHoverClipSide_ = newCSide;
            studioHoverMusicIdx_ = newMIdx;
            studioHoverMusicSide_ = newMSide;
            studioHoverOverlayIdx_ = newOIdx;
            studioHoverOverlaySide_ = newOSide;
            studioHoverFxIdx_ = newFxHov;
            studioHoverFrameIdx_ = newFrmIdx;
            studioHoverFrameSide_ = newFrmSide;
            studioHoverStageCorner_ = newStageCorner;
            studioLayerValid_ = false;
            studioPlayheadFastTick_ = false;
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        int prevHovBtn = hoverBtnId_;
        UpdateHover(mx, my);
        if (hoverBtnId_ != prevHovBtn) {
            studioLayerValid_ = false;
            studioPlayheadFastTick_ = false;
        }
        return true;
    }
    studioLayerValid_ = false;
    studioPlayheadFastTick_ = false;
    const StudioGeometry gm = CalcStudioGeom(cli.right, cli.bottom, static_cast<int>(dpi_));
    auto rippleFrom = [&](size_t idx) {
        if (studioDragOrigStarts_.size() != studioClips_.size()) return;
        for (size_t j = idx + 1; j < studioClips_.size(); ++j) {
            double prevEnd = std::max(0.0, studioClips_[j - 1].timelineStartSec) + ClipOutDur(studioClips_[j - 1]);
            studioClips_[j].timelineStartSec = std::max(studioDragOrigStarts_[j], prevEnd);
        }
    };
    auto autoPanDrag = [&](double leftEdgeSec, double rightEdgeSec) {
        double visSec = std::max(1.0, static_cast<double>(gm.tlViewRc.right - gm.tlViewRc.left - S(36)) / studioPxPerSec_);
        if (rightEdgeSec > studioTimelineScrollSec_ + visSec) {
            double shiftSec = rightEdgeSec - (studioTimelineScrollSec_ + visSec);
            studioTimelineScrollSec_ += shiftSec;
            studioDragStartX_ -= static_cast<int>(std::lround(shiftSec * studioPxPerSec_));
        } else if (leftEdgeSec < studioTimelineScrollSec_) {
            double newScroll = std::max(0.0, leftEdgeSec);
            double shiftSec = studioTimelineScrollSec_ - newScroll;
            if (shiftSec > 0.0) {
                studioTimelineScrollSec_ = newScroll;
                studioDragStartX_ += static_cast<int>(std::lround(shiftSec * studioPxPerSec_));
            }
        }
    };

    if (studioDragMode_ == 1) {
        double target = std::max(0.0, studioTimelineScrollSec_ + static_cast<double>(mx - gm.tlViewRc.left) / studioPxPerSec_);
        ULONGLONG now = GetTickCount64();
        bool doScrub = (now - studioLastScrubMs_ >= 85);
        if (doScrub) studioLastScrubMs_ = now;
        StudioSeekTimeline(target, doScrub);
        if (!doScrub) SyncStudioFxOverlay();
        return true;
    }
    if (studioDragMode_ == 2 && studioDragIdx_ >= 0 && studioDragIdx_ < static_cast<int>(studioClips_.size())) {
        const size_t idx = static_cast<size_t>(studioDragIdx_);
        auto& c = studioClips_[idx];
        const double origEnd = studioDragOrigB_ + studioDragOrigC_;
        const double minLeftTl = (idx > 0 && studioDragOrigStarts_.size() == studioClips_.size())
            ? (studioDragOrigStarts_[idx - 1] + ClipOutDur(studioClips_[idx - 1]))
            : 0.0;
        const double maxOutAllowed = std::max(0.1, origEnd - minLeftTl);
        const double minTrimByGap = std::max(0.0, c.trimEndSec - maxOutAllowed * std::max(0.5, c.speed));
        double dt = (static_cast<double>(mx - studioDragStartX_) / studioPxPerSec_) * c.speed;
        c.trimStartSec = std::max(minTrimByGap, std::min(c.trimEndSec - 0.25, studioDragOrigA_ + dt));
        double newOutDur = ClipOutDur(c);
        c.timelineStartSec = std::max(minLeftTl, origEnd - newOutDur);
        rippleFrom(idx);
        autoPanDrag(c.timelineStartSec, c.timelineStartSec + newOutDur);
        studioPlayheadSec_ = c.timelineStartSec;
        ULONGLONG now = GetTickCount64();
        if (now - studioLastScrubMs_ >= 75) { studioLastScrubMs_ = now; SyncStudioMediaState(true); }
        InvalidateRect(hwnd_, nullptr, FALSE);
        return true;
    }
    if (studioDragMode_ == 3 && studioDragIdx_ >= 0 && studioDragIdx_ < static_cast<int>(studioClips_.size())) {
        const size_t idx = static_cast<size_t>(studioDragIdx_);
        auto& c = studioClips_[idx];
        double dt = (static_cast<double>(mx - studioDragStartX_) / studioPxPerSec_) * c.speed;
        double rawEnd = studioDragOrigA_ + dt;
        c.trimEndSec = std::min(c.sourceDurSec, std::max(c.trimStartSec + 0.25, rawEnd));
        c.timelineStartSec = studioDragOrigB_;
        double outDur = ClipOutDur(c);
        double rightEdgeSec = c.timelineStartSec + outDur;
        rippleFrom(idx);
        autoPanDrag(c.timelineStartSec, rightEdgeSec);
        if (rawEnd > c.sourceDurSec + 0.10) {
            SetFooterMessage(L"Klip zaten maksimum süresinde — daha uzun yapmak için 'Hız' butonundan hızı düşürebilirsiniz.");
        }
        studioPlayheadSec_ = c.timelineStartSec + std::max(0.02, outDur - 0.04);
        ULONGLONG now = GetTickCount64();
        if (now - studioLastScrubMs_ >= 75) { studioLastScrubMs_ = now; SyncStudioMediaState(true); }
        InvalidateRect(hwnd_, nullptr, FALSE);
        return true;
    }
    if (studioDragMode_ == 10 && studioDragIdx_ >= 0 && studioDragIdx_ < static_cast<int>(studioClips_.size()) &&
        studioDragOrigStarts_.size() == studioClips_.size()) {
        if (!studioClipDragged_ && std::abs(mx - studioDragStartX_) < S(4)) {
            return true;
        }
        if (!studioClipDragged_) {
            studioClipDragged_ = true;
            if (studioPlaying_) {
                studioPlaying_ = false;
                if (studioPlayer_) studioPlayer_->Pause();
                if (studioMicPlayer_) studioMicPlayer_->Pause();
                if (studioOverlayPlayer_) studioOverlayPlayer_->Pause();
                if (studioMusicPlayer_) studioMusicPlayer_->Pause();
            }
            studioGapLastTickMs_ = 0;
        }
        const size_t idx = static_cast<size_t>(studioDragIdx_);
        auto& c = studioClips_[idx];
        const double outDur = ClipOutDur(c);
        const double minStart = (idx > 0)
            ? (studioDragOrigStarts_[idx - 1] + ClipOutDur(studioClips_[idx - 1]))
            : 0.0;
        double dt = static_cast<double>(mx - studioDragStartX_) / studioPxPerSec_;
        double cand = std::max(minStart, studioDragOrigA_ + dt);

        const double snapThresh = std::min(1.5, 8.0 / studioPxPerSec_);
        if (std::abs(cand - minStart) < snapThresh) cand = minStart;
        else if (idx == 0 && std::abs(cand - 0.0) < snapThresh) cand = 0.0;
        else if (std::abs(cand - studioPlayheadSec_) < snapThresh) cand = studioPlayheadSec_;
        else if (std::abs((cand + outDur) - studioPlayheadSec_) < snapThresh) {
            cand = std::max(minStart, studioPlayheadSec_ - outDur);
        } else if (idx + 1 < studioClips_.size() &&
                   std::abs((cand + outDur) - studioDragOrigStarts_[idx + 1]) < snapThresh) {
            cand = std::max(minStart, studioDragOrigStarts_[idx + 1] - outDur);
        }

        c.timelineStartSec = cand;
        rippleFrom(idx);
        autoPanDrag(cand, cand + outDur);
        SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
        InvalidateRect(hwnd_, nullptr, FALSE);
        return true;
    }
    if (studioDragMode_ == 11 && studioDragIdx_ >= 0 && studioDragIdx_ < static_cast<int>(studioTransitions_.size())) {
        auto& fx = studioTransitions_[static_cast<size_t>(studioDragIdx_)];
        double dt = static_cast<double>(mx - studioDragStartX_) / studioPxPerSec_;
        double maxTl = std::max(2.0, StudioTotalDuration() + 2.0);
        double cand = std::max(0.0, std::min(maxTl, studioDragOrigA_ + dt));
        double snapThresh = std::min(1.5, 8.0 / studioPxPerSec_);
        if (std::abs(cand - 0.0) < snapThresh) cand = 0.0;
        else if (std::abs(cand - studioPlayheadSec_) < snapThresh) cand = studioPlayheadSec_;
        else {
            for (const auto& c : studioClips_) {
                double cs = std::max(0.0, c.timelineStartSec);
                double ce = cs + ClipOutDur(c);
                if (std::abs(cand - cs) < snapThresh) { cand = cs; break; }
                if (std::abs(cand - ce) < snapThresh) { cand = ce; break; }
            }
        }
        fx.timelineSec = cand;
        autoPanDrag(std::max(0.0, cand - fx.durationSec * 0.5), cand + fx.durationSec * 0.5);
        SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
        InvalidateRect(hwnd_, nullptr, FALSE);
        return true;
    }
    if (studioDragMode_ == 12 && studioDragIdx_ >= 0 && studioDragIdx_ < static_cast<int>(studioFrames_.size())) {
        auto& fr = studioFrames_[static_cast<size_t>(studioDragIdx_)];
        const RECT canvasRc = CalcStageCanvasRect(gm, studioVertical916_, static_cast<int>(dpi_));
        const double dnx = static_cast<double>(mx - studioDragStartX_) / std::max<int>(1, canvasRc.right - canvasRc.left);
        const double dny = static_cast<double>(my - studioDragStartY_) / std::max<int>(1, canvasRc.bottom - canvasRc.top);
        const int handle = static_cast<int>(std::lround(studioDragOrigD_));
        const double origS = studioDragOrigA_;
        const double origX = studioDragOrigB_;
        const double origY = studioDragOrigC_;
        if (handle == 5) {
            if (!studioStageBodyDragged_ && std::abs(mx - studioDragStartX_) < S(4) && std::abs(my - studioDragStartY_) < S(4)) {
                return true;
            }
            if (!studioStageBodyDragged_) {
                studioStageBodyDragged_ = true;
                if (studioPlaying_) {
                    studioPlaying_ = false;
                    if (studioPlayer_) studioPlayer_->Pause();
                    if (studioMicPlayer_) studioMicPlayer_->Pause();
                    if (studioOverlayPlayer_) studioOverlayPlayer_->Pause();
                    if (studioMusicPlayer_) studioMusicPlayer_->Pause();
                }
                studioGapLastTickMs_ = 0;
            }
            const double half = fr.scale * 0.5;
            double cx = std::max(half, std::min(1.0 - half, origX + dnx));
            double cy = std::max(half, std::min(1.0 - half, origY + dny));
            if (std::abs(cx - 0.5) < 0.025) cx = 0.5;
            if (std::abs(cy - 0.5) < 0.025) cy = 0.5;
            fr.centerX = cx;
            fr.centerY = cy;
        } else if (handle >= 1 && handle <= 4) {
            const double origL = origX - origS * 0.5;
            const double origR = origX + origS * 0.5;
            const double origT = origY - origS * 0.5;
            const double origB = origY + origS * 0.5;
            const double signX = (handle == 1 || handle == 3) ? -1.0 : +1.0;
            const double signY = (handle == 1 || handle == 2) ? -1.0 : +1.0;
            const double anchorX = (signX > 0.0) ? origL : origR;
            const double anchorY = (signY > 0.0) ? origT : origB;
            const double maxS = std::min((signX > 0.0) ? (1.0 - anchorX) : anchorX,
                                         (signY > 0.0) ? (1.0 - anchorY) : anchorY);
            const double newS = std::max(0.20, std::min(maxS, origS + (signX * dnx + signY * dny) * 0.5));
            if (newS >= 0.985 && maxS >= 0.99) {
                fr.scale = 1.0;
                fr.centerX = 0.5;
                fr.centerY = 0.5;
            } else {
                fr.scale = newS;
                fr.centerX = anchorX + signX * newS * 0.5;
                fr.centerY = anchorY + signY * newS * 0.5;
            }
        }
        SyncStudioVideoFrameRect();
        InvalidateRect(hwnd_, nullptr, FALSE);
        return true;
    }
    if ((studioDragMode_ == 13 || studioDragMode_ == 14 || studioDragMode_ == 15) &&
        studioDragIdx_ >= 0 && studioDragIdx_ < static_cast<int>(studioFrames_.size())) {
        auto& fr = studioFrames_[static_cast<size_t>(studioDragIdx_)];
        const double dt = static_cast<double>(mx - studioDragStartX_) / studioPxPerSec_;
        const double maxTl = std::max(2.0, StudioTotalDuration() + 2.0);
        const double snapThresh = std::min(1.5, 8.0 / studioPxPerSec_);
        auto snapTime = [&](double val) {
            if (std::abs(val - 0.0) < snapThresh) return 0.0;
            if (std::abs(val - studioPlayheadSec_) < snapThresh) return studioPlayheadSec_;
            for (const auto& c : studioClips_) {
                double cs = std::max(0.0, c.timelineStartSec);
                double ce = cs + ClipOutDur(c);
                if (std::abs(val - cs) < snapThresh) return cs;
                if (std::abs(val - ce) < snapThresh) return ce;
            }
            return val;
        };
        if (studioDragMode_ == 13) {
            double cand = snapTime(std::max(0.0, std::min(studioDragOrigB_ - 0.25, studioDragOrigA_ + dt)));
            fr.startSec = std::max(0.0, std::min(fr.endSec - 0.25, cand));
            autoPanDrag(fr.startSec, fr.endSec);
        } else if (studioDragMode_ == 14) {
            double cand = snapTime(std::max(studioDragOrigA_ + 0.25, std::min(maxTl, studioDragOrigB_ + dt)));
            fr.endSec = std::max(fr.startSec + 0.25, cand);
            autoPanDrag(fr.startSec, fr.endSec);
        } else {
            double span = std::max(0.25, studioDragOrigC_);
            double cand = snapTime(std::max(0.0, std::min(maxTl, studioDragOrigA_ + dt)));
            if (cand != studioDragOrigA_ + dt) cand = std::max(0.0, cand);
            fr.startSec = cand;
            fr.endSec = cand + span;
            autoPanDrag(fr.startSec, fr.endSec);
        }
        SyncStudioVideoFrameRect();
        InvalidateRect(hwnd_, nullptr, FALSE);
        return true;
    }
    if (studioDragMode_ == 4 && studioDragIdx_ >= 0 && studioDragIdx_ < static_cast<int>(studioMusic_.size())) {
        auto& m = studioMusic_[static_cast<size_t>(studioDragIdx_)];
        double dt = static_cast<double>(mx - studioDragStartX_) / studioPxPerSec_;
        double cand = std::max(0.0, studioDragOrigA_ + dt);
        double snapThresh = std::min(1.5, 8.0 / studioPxPerSec_);
        if (std::abs(cand - 0.0) < snapThresh) cand = 0.0;
        if (std::abs(cand - studioPlayheadSec_) < snapThresh) cand = studioPlayheadSec_;
        for (const auto& c : studioClips_) {
            double cStart = std::max(0.0, c.timelineStartSec);
            double cEnd = cStart + ClipOutDur(c);
            if (std::abs(cand - cStart) < snapThresh) { cand = cStart; break; }
            if (std::abs(cand - cEnd) < snapThresh) { cand = cEnd; break; }
        }
        m.timelineStartSec = cand;
        InvalidateRect(hwnd_, nullptr, FALSE);
        return true;
    }
    if (studioDragMode_ == 5 && studioDragIdx_ >= 0 && studioDragIdx_ < static_cast<int>(studioMusic_.size())) {
        auto& m = studioMusic_[static_cast<size_t>(studioDragIdx_)];
        double dt = static_cast<double>(mx - studioDragStartX_) / studioPxPerSec_;
        double minDt = std::max(-studioDragOrigA_, -studioDragOrigC_);
        double maxDt = studioDragOrigB_ - 0.3;
        dt = std::max(minDt, std::min(maxDt, dt));
        m.timelineStartSec = studioDragOrigA_ + dt;
        m.trimStartSec = studioDragOrigC_ + dt;
        m.durationSec = studioDragOrigB_ - dt;
        InvalidateRect(hwnd_, nullptr, FALSE);
        return true;
    }
    if (studioDragMode_ == 6 && studioDragIdx_ >= 0 && studioDragIdx_ < static_cast<int>(studioMusic_.size())) {
        auto& m = studioMusic_[static_cast<size_t>(studioDragIdx_)];
        double dt = static_cast<double>(mx - studioDragStartX_) / studioPxPerSec_;
        m.durationSec = std::max(0.3, std::min(m.sourceDurSec - m.trimStartSec, studioDragOrigB_ + dt));
        InvalidateRect(hwnd_, nullptr, FALSE);
        return true;
    }
    if (studioDragMode_ == 16 && studioDragIdx_ >= 0 && studioDragIdx_ < static_cast<int>(studioOverlayClips_.size())) {
        auto& ov = studioOverlayClips_[static_cast<size_t>(studioDragIdx_)];
        const RECT canvasRc = CalcStageCanvasRect(gm, studioVertical916_, static_cast<int>(dpi_));
        const double dnx = static_cast<double>(mx - studioDragStartX_) / std::max<int>(1, canvasRc.right - canvasRc.left);
        const double dny = static_cast<double>(my - studioDragStartY_) / std::max<int>(1, canvasRc.bottom - canvasRc.top);
        const int corner = static_cast<int>(std::lround(studioDragOrigD_)) - 100;
        const double origS = studioDragOrigA_;
        const double origX = studioDragOrigB_;
        const double origY = studioDragOrigC_;
        if (corner == 5) {
            if (!studioStageBodyDragged_ && std::abs(mx - studioDragStartX_) < S(4) && std::abs(my - studioDragStartY_) < S(4)) {
                return true;
            }
            if (!studioStageBodyDragged_) {
                studioStageBodyDragged_ = true;
                if (studioPlaying_) {
                    studioPlaying_ = false;
                    if (studioPlayer_) studioPlayer_->Pause();
                    if (studioMicPlayer_) studioMicPlayer_->Pause();
                    if (studioOverlayPlayer_) studioOverlayPlayer_->Pause();
                    if (studioMusicPlayer_) studioMusicPlayer_->Pause();
                }
                studioGapLastTickMs_ = 0;
            }
            const double half = ov.pipScale * 0.5;
            double cx = std::max(half, std::min(1.0 - half, origX + dnx));
            double cy = std::max(half, std::min(1.0 - half, origY + dny));
            if (std::abs(cx - 0.5) < 0.025) cx = 0.5;
            if (std::abs(cy - 0.5) < 0.025) cy = 0.5;
            ov.pipCenterX = cx;
            ov.pipCenterY = cy;
        } else if (corner >= 1 && corner <= 4) {
            const double origL = origX - origS * 0.5;
            const double origR = origX + origS * 0.5;
            const double origT = origY - origS * 0.5;
            const double origB = origY + origS * 0.5;
            const double signX = (corner == 1 || corner == 3) ? -1.0 : +1.0;
            const double signY = (corner == 1 || corner == 2) ? -1.0 : +1.0;
            const double anchorX = (signX > 0.0) ? origL : origR;
            const double anchorY = (signY > 0.0) ? origT : origB;
            const double maxS = std::min((signX > 0.0) ? (1.0 - anchorX) : anchorX,
                                         (signY > 0.0) ? (1.0 - anchorY) : anchorY);
            const double newS = std::max(0.15, std::min(maxS, origS + (signX * dnx + signY * dny) * 0.5));
            if (newS >= 0.985 && maxS >= 0.99) {
                ov.pipScale = 1.0;
                ov.pipCenterX = 0.5;
                ov.pipCenterY = 0.5;
            } else {
                ov.pipScale = newS;
                ov.pipCenterX = anchorX + signX * newS * 0.5;
                ov.pipCenterY = anchorY + signY * newS * 0.5;
            }
        }
        SyncStudioVideoFrameRect();
        InvalidateRect(hwnd_, nullptr, FALSE);
        return true;
    }
    if (studioDragMode_ == 17 && studioDragIdx_ >= 0 && studioDragIdx_ < static_cast<int>(studioOverlayClips_.size())) {
        auto& ov = studioOverlayClips_[static_cast<size_t>(studioDragIdx_)];
        const double origEnd = studioDragOrigB_ + studioDragOrigC_;
        const double minTrimByStart = std::max(0.0, ov.trimEndSec - origEnd * std::max(0.5, ov.speed));
        double dt = (static_cast<double>(mx - studioDragStartX_) / studioPxPerSec_) * ov.speed;
        ov.trimStartSec = std::max(minTrimByStart, std::min(ov.trimEndSec - 0.25, studioDragOrigA_ + dt));
        double newOutDur = ClipOutDur(ov);
        ov.timelineStartSec = std::max(0.0, origEnd - newOutDur);
        autoPanDrag(ov.timelineStartSec, ov.timelineStartSec + newOutDur);
        studioPlayheadSec_ = ov.timelineStartSec;
        ULONGLONG now = GetTickCount64();
        if (now - studioLastScrubMs_ >= 75) { studioLastScrubMs_ = now; SyncStudioMediaState(true); }
        InvalidateRect(hwnd_, nullptr, FALSE);
        return true;
    }
    if (studioDragMode_ == 18 && studioDragIdx_ >= 0 && studioDragIdx_ < static_cast<int>(studioOverlayClips_.size())) {
        auto& ov = studioOverlayClips_[static_cast<size_t>(studioDragIdx_)];
        double dt = (static_cast<double>(mx - studioDragStartX_) / studioPxPerSec_) * ov.speed;
        ov.trimEndSec = std::min(ov.sourceDurSec, std::max(ov.trimStartSec + 0.25, studioDragOrigA_ + dt));
        ov.timelineStartSec = studioDragOrigB_;
        double outDur = ClipOutDur(ov);
        autoPanDrag(ov.timelineStartSec, ov.timelineStartSec + outDur);
        studioPlayheadSec_ = ov.timelineStartSec + std::max(0.02, outDur - 0.04);
        ULONGLONG now = GetTickCount64();
        if (now - studioLastScrubMs_ >= 75) { studioLastScrubMs_ = now; SyncStudioMediaState(true); }
        InvalidateRect(hwnd_, nullptr, FALSE);
        return true;
    }
    if (studioDragMode_ == 19 && studioDragIdx_ >= 0 && studioDragIdx_ < static_cast<int>(studioOverlayClips_.size())) {
        if (!studioClipDragged_ && std::abs(mx - studioDragStartX_) < S(4)) {
            return true;
        }
        if (!studioClipDragged_) {
            studioClipDragged_ = true;
            if (studioPlaying_) {
                studioPlaying_ = false;
                if (studioPlayer_) studioPlayer_->Pause();
                if (studioMicPlayer_) studioMicPlayer_->Pause();
                if (studioOverlayPlayer_) studioOverlayPlayer_->Pause();
                if (studioMusicPlayer_) studioMusicPlayer_->Pause();
            }
            studioGapLastTickMs_ = 0;
        }
        auto& ov = studioOverlayClips_[static_cast<size_t>(studioDragIdx_)];
        const double outDur = ClipOutDur(ov);
        double dt = static_cast<double>(mx - studioDragStartX_) / studioPxPerSec_;
        double cand = std::max(0.0, studioDragOrigA_ + dt);
        const double snapThresh = std::min(1.5, 8.0 / studioPxPerSec_);
        if (std::abs(cand - 0.0) < snapThresh) cand = 0.0;
        else if (std::abs(cand - studioPlayheadSec_) < snapThresh) cand = studioPlayheadSec_;
        else if (std::abs((cand + outDur) - studioPlayheadSec_) < snapThresh) cand = std::max(0.0, studioPlayheadSec_ - outDur);
        else {
            for (const auto& c : studioClips_) {
                double cs = std::max(0.0, c.timelineStartSec);
                double ce = cs + ClipOutDur(c);
                if (std::abs(cand - cs) < snapThresh) { cand = cs; break; }
                if (std::abs(cand - ce) < snapThresh) { cand = ce; break; }
                if (std::abs((cand + outDur) - ce) < snapThresh) { cand = std::max(0.0, ce - outDur); break; }
            }
        }
        ov.timelineStartSec = cand;
        autoPanDrag(cand, cand + outDur);
        SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
        InvalidateRect(hwnd_, nullptr, FALSE);
        return true;
    }
    if (studioDragMode_ == 7 && studioDragIdx_ >= 0) {
        auto& vec = (studioDragOrigA_ >= 0.5) ? studioOverlayClips_ : studioClips_;
        if (studioDragIdx_ < static_cast<int>(vec.size())) {
            double r = std::max(0.0, std::min(1.0, static_cast<double>(mx - gm.gameSlRc.left) / std::max(1L, gm.gameSlRc.right - gm.gameSlRc.left)));
            vec[static_cast<size_t>(studioDragIdx_)].gameVolPct = static_cast<int>(std::lround(r * 200.0));
            SyncStudioMediaState(false);
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return true;
    }
    if (studioDragMode_ == 8 && studioDragIdx_ >= 0) {
        auto& vec = (studioDragOrigA_ >= 0.5) ? studioOverlayClips_ : studioClips_;
        if (studioDragIdx_ < static_cast<int>(vec.size())) {
            double r = std::max(0.0, std::min(1.0, static_cast<double>(mx - gm.micSlRc.left) / std::max(1L, gm.micSlRc.right - gm.micSlRc.left)));
            vec[static_cast<size_t>(studioDragIdx_)].micVolPct = static_cast<int>(std::lround(r * 200.0));
            SyncStudioMediaState(false);
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return true;
    }
    if (studioDragMode_ == 9 && studioSelMusic_ >= 0 && studioSelMusic_ < static_cast<int>(studioMusic_.size())) {
        double r = std::max(0.0, std::min(1.0, static_cast<double>(mx - gm.musSlRc.left) / std::max(1L, gm.musSlRc.right - gm.musSlRc.left)));
        studioMusic_[static_cast<size_t>(studioSelMusic_)].volPct = static_cast<int>(std::lround(r * 200.0));
        SyncStudioMediaState(false);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return true;
    }
    return true;
}

bool MainWindow::OnStudioLButtonUp(int mx, int my) {
    if (!studioOpen_ || activeTab_ != 1) return false;
    if (studioDragMode_ != 0) {
        int m = studioDragMode_;
        int dIdx = studioDragIdx_;
        const bool savedClipDragged = studioClipDragged_;
        const bool savedStageBodyDragged = studioStageBodyDragged_;
        studioDragMode_ = 0;
        studioDragIdx_ = -1;
        studioHoverClipIdx_ = -1;
        studioHoverClipSide_ = 0;
        studioHoverOverlayIdx_ = -1;
        studioHoverOverlaySide_ = 0;
        studioHoverMusicIdx_ = -1;
        studioHoverMusicSide_ = 0;
        studioHoverFxIdx_ = -1;
        studioHoverFrameIdx_ = -1;
        studioHoverFrameSide_ = 0;
        studioHoverStageCorner_ = 0;
        ReleaseCapture();
        if (m == 16 && dIdx >= 0 && dIdx < static_cast<int>(studioOverlayClips_.size())) {
            const int stHandle = static_cast<int>(std::lround(studioDragOrigD_));
            const bool wasOvBodyClick = (stHandle == 105 && !savedStageBodyDragged);
            studioStageBodyDragged_ = false;
            if (!wasOvBodyClick) {
                SetFooterMessage(L"Üst katman (V2 / PiP) boyutu veya konumu güncellendi.");
            }
            SyncStudioVideoFrameRect();
            if (wasOvBodyClick) StudioTogglePlayPause();
        } else if (m == 12 && dIdx >= 0 && dIdx < static_cast<int>(studioFrames_.size())) {
            const int stHandle = static_cast<int>(std::lround(studioDragOrigD_));
            const bool wasShrunkBodyClick = (stHandle == 5 && !savedStageBodyDragged);
            studioStageBodyDragged_ = false;
            if (studioFrames_[static_cast<size_t>(dIdx)].scale >= 0.995) {
                studioFrames_.erase(studioFrames_.begin() + dIdx);
                studioSelFrame_ = -1;
                if (!studioClips_.empty()) studioSelClip_ = 0;
            } else {
                SetFooterMessage(L"Çerçeve küçültüldü: Alt V1 çubuğundan süresini ayarlayabilir veya tuvalde taşıyabilirsiniz.");
            }
            SyncStudioVideoFrameRect();
            if (wasShrunkBodyClick) StudioTogglePlayPause();
        } else if (m == 13 || m == 14 || m == 15) {
            SyncStudioVideoFrameRect();
        } else if (m == 17 && dIdx >= 0 && dIdx < static_cast<int>(studioOverlayClips_.size())) {
            studioPlayheadSec_ = std::max(0.0, std::min(StudioTotalDuration(), studioOverlayClips_[static_cast<size_t>(dIdx)].timelineStartSec));
        } else if (m == 18 && dIdx >= 0 && dIdx < static_cast<int>(studioOverlayClips_.size())) {
            const auto& ov = studioOverlayClips_[static_cast<size_t>(dIdx)];
            double outDur = ClipOutDur(ov);
            studioPlayheadSec_ = std::max(0.0, std::min(StudioTotalDuration(), ov.timelineStartSec + std::max(0.02, outDur - 0.04)));
        } else if (m == 2 && dIdx >= 0 && dIdx < static_cast<int>(studioClips_.size())) {
            studioPlayheadSec_ = std::max(0.0, std::min(StudioTotalDuration(), studioClips_[static_cast<size_t>(dIdx)].timelineStartSec));
        } else if (m == 3 && dIdx >= 0 && dIdx < static_cast<int>(studioClips_.size())) {
            const auto& c = studioClips_[static_cast<size_t>(dIdx)];
            double outDur = ClipOutDur(c);
            studioPlayheadSec_ = std::max(0.0, std::min(StudioTotalDuration(), c.timelineStartSec + std::max(0.02, outDur - 0.04)));
        }
        const bool wasClipMoveDrag = (m == 10 && savedClipDragged);
        const bool wasClipClick = (m == 10 && !savedClipDragged);
        const bool wasOvMoveDrag = (m == 19 && savedClipDragged);
        const bool wasOvClick = (m == 19 && !savedClipDragged);
        const double clickSeekSec = studioDragOrigB_;
        studioClipDragged_ = false;
        studioDragOrigStarts_.clear();
        RECT cli{}; GetClientRect(hwnd_, &cli);
        studioHoverStageCorner_ = StudioHitTestStageHandle(mx, my, cli.right, cli.bottom);
        studioHoverFxIdx_ = (studioHoverStageCorner_ == 0) ? StudioHitTestTransition(mx, my, cli.right, cli.bottom) : -1;
        if (studioHoverStageCorner_ == 0 && studioHoverFxIdx_ < 0) {
            StudioHitTestFrameBar(mx, my, cli.right, cli.bottom, studioHoverFrameIdx_, studioHoverFrameSide_);
        }
        int hKind = 0, hIdx = -1, hSide = 0;
        double dummyAcc = 0.0;
        if (studioHoverStageCorner_ == 0 && studioHoverFxIdx_ < 0 && studioHoverFrameIdx_ < 0 &&
            StudioHitTestTrimEdge(mx, my, cli.right, cli.bottom, hKind, hIdx, hSide, dummyAcc)) {
            if (hKind == 1) { studioHoverClipIdx_ = hIdx; studioHoverClipSide_ = hSide; }
            else if (hKind == 2) { studioHoverMusicIdx_ = hIdx; studioHoverMusicSide_ = hSide; }
            else if (hKind == 3) { studioHoverOverlayIdx_ = hIdx; studioHoverOverlaySide_ = hSide; }
        }
        if (wasClipClick || wasOvClick) StudioSeekTimeline(clickSeekSec, true);
        else if (m == 1 || m == 2 || m == 3 || wasClipMoveDrag || m == 17 || m == 18 || wasOvMoveDrag) {
            if (wasClipMoveDrag) studioLoadedClipIdx_ = -1;
            if (wasOvMoveDrag) studioLoadedOverlayIdx_ = -1;
            SyncStudioMediaState(true);
        }
        else if (m == 4 || m == 5 || m == 6) SyncStudioMediaState(false);
        if (m == 1 || m == 11) SyncStudioFxOverlay();
        studioLayerValid_ = false;
        studioPlayheadFastTick_ = false;
        InvalidateRect(hwnd_, nullptr, FALSE);
        return true;
    }
    if (pressedBtnId_ != 0) {
        int target = pressedBtnId_;
        pressedBtnId_ = 0;
        ReleaseCapture();
        studioLayerValid_ = false;
        studioPlayheadFastTick_ = false;
        InvalidateRect(hwnd_, nullptr, FALSE);
        if (HitTestCustomButton(mx, my) == target) OnStudioButtonClick(target);
        return true;
    }
    return true;
}

bool MainWindow::OnStudioMouseWheel(int mx, int my, int delta, bool ctrl) {
    if (!studioOpen_ || activeTab_ != 1) return false;
    RECT cli{}; GetClientRect(hwnd_, &cli);
    const StudioGeometry gm = CalcStudioGeom(cli.right, cli.bottom, static_cast<int>(dpi_));
    if (my >= gm.timelineTop && mx >= gm.tlViewRc.left - S(10)) {
        if (ctrl) {
            double factor = (delta > 0) ? 1.22 : (1.0 / 1.22);
            studioPxPerSec_ = std::max(kStudioMinPxPerSec, std::min(kStudioMaxPxPerSec, studioPxPerSec_ * factor));
        } else {
            double shift = ((delta > 0) ? -1.0 : 1.0) * (120.0 / studioPxPerSec_);
            studioTimelineScrollSec_ = std::max(0.0, studioTimelineScrollSec_ + shift);
        }
        studioLayerValid_ = false;
        studioPlayheadFastTick_ = false;
        InvalidateRect(hwnd_, nullptr, FALSE);
        return true;
    }
    if (mx < gm.leftW && studioLeftTab_ == 0) {
        studioLibScroll_ = std::max(0, studioLibScroll_ + ((delta > 0) ? -1 : 1));
        studioLayerValid_ = false;
        studioPlayheadFastTick_ = false;
        InvalidateRect(hwnd_, nullptr, FALSE);
        return true;
    }
    return true;
}

bool MainWindow::OnStudioButtonClick(int target) {
    studioLayerValid_ = false;
    studioPlayheadFastTick_ = false;
    if (target >= ui::BTN_STU_ADD_OVR_BASE && target < ui::BTN_STU_ADD_OVR_BASE + 500) {
        int ci = target - ui::BTN_STU_ADD_OVR_BASE;
        if (ci >= 0 && ci < static_cast<int>(clips_.size())) StudioAddClipToOverlay(static_cast<size_t>(ci));
        return true;
    }
    if (target >= ui::BTN_STU_ADD_CLIP_BASE && target < ui::BTN_STU_ADD_MUSIC_BASE) {
        int ci = target - ui::BTN_STU_ADD_CLIP_BASE;
        if (ci >= 0 && ci < static_cast<int>(clips_.size())) StudioAddClipFromLibrary(static_cast<size_t>(ci));
        return true;
    }
    if (target >= ui::BTN_STU_ADD_MUSIC_BASE && target < ui::BTN_STU_ADD_MUSIC_BASE + 500) {
        int ri = target - ui::BTN_STU_ADD_MUSIC_BASE;
        if (ri >= 0 && ri < static_cast<int>(studioRecentAudio_.size())) {
            StudioAddMusicFile(studioRecentAudio_[static_cast<size_t>(ri)]);
        }
        return true;
    }
    if (target >= ui::BTN_STU_ADD_FX_BASE && target < ui::BTN_STU_ADD_FX_BASE + kNumStudioFxPresets) {
        int fi = target - ui::BTN_STU_ADD_FX_BASE;
        StudioAddTransition(kStudioFxPresets[fi].type);
        return true;
    }

    switch (target) {
        case ui::BTN_STU_EXIT: CloseStudio(); return true;
        case ui::BTN_STU_RENDER: StartStudioRender(); return true;
        case ui::BTN_STU_CANCEL:
            trimCancel_.store(true);
            SetFooterMessage(L"Render iptal ediliyor...");
            return true;
        case ui::BTN_STU_ASPECT:
            if (!trimBusy_) {
                studioVertical916_ = !studioVertical916_;
                RECT cli{}; GetClientRect(hwnd_, &cli);
                UpdateStudioLayout(cli.right, cli.bottom);
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        case ui::BTN_STU_FADE:
            if (!trimBusy_) { studioFade_ = !studioFade_; InvalidateRect(hwnd_, nullptr, FALSE); }
            return true;
        case ui::BTN_STU_TARGET:
            if (!trimBusy_) {
                if (studioTargetMb_ == 0) studioTargetMb_ = 10;
                else if (studioTargetMb_ == 10) studioTargetMb_ = 20;
                else studioTargetMb_ = 0;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        case ui::BTN_STU_LEFT_CLIPS:
            studioLeftTab_ = 0; InvalidateRect(hwnd_, nullptr, FALSE); return true;
        case ui::BTN_STU_LEFT_MUSIC:
            studioLeftTab_ = 1; InvalidateRect(hwnd_, nullptr, FALSE); return true;
        case ui::BTN_STU_LEFT_FX:
            studioLeftTab_ = 2; InvalidateRect(hwnd_, nullptr, FALSE); return true;
        case ui::BTN_STU_PICK_MP3:
            StudioAddMusicFile(L""); return true;
        case ui::BTN_STU_PLAYPAUSE:
            StudioTogglePlayPause(); return true;
        case ui::BTN_STU_TO_START:
            StudioSeekTimeline(0.0, true); return true;
        case ui::BTN_STU_SPLIT:
            StudioSplitAtPlayhead(); return true;
        case ui::BTN_STU_DELETE:
            StudioDeleteSelection(); return true;
        case ui::BTN_STU_MOVE_LEFT:
            StudioMoveSelectedClip(-1); return true;
        case ui::BTN_STU_MOVE_RIGHT:
            StudioMoveSelectedClip(+1); return true;
        case ui::BTN_STU_SPEED:
            StudioCycleClipSpeed(); return true;
        case ui::BTN_STU_TOGGLE_TRACK:
            StudioToggleSelectedClipTrack(); return true;
        case ui::BTN_STU_GAME_MUTE: {
            const bool useOv = (studioSelOverlay_ >= 0 && studioSelOverlay_ < static_cast<int>(studioOverlayClips_.size())) ||
                               (studioSelClip_ < 0 && studioClips_.empty() && !studioOverlayClips_.empty());
            if (useOv) {
                int oi = (studioSelOverlay_ >= 0 && studioSelOverlay_ < static_cast<int>(studioOverlayClips_.size())) ? studioSelOverlay_ : 0;
                if (oi < static_cast<int>(studioOverlayClips_.size())) {
                    studioSelOverlay_ = oi; studioSelClip_ = -1;
                    auto& c = studioOverlayClips_[static_cast<size_t>(oi)];
                    c.gameVolPct = (c.gameVolPct > 0) ? 0 : 100;
                    SyncStudioMediaState(false);
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
            } else if (!studioClips_.empty()) {
                int ci = (studioSelClip_ >= 0 && studioSelClip_ < static_cast<int>(studioClips_.size())) ? studioSelClip_ : 0;
                studioSelClip_ = ci; studioSelOverlay_ = -1;
                auto& c = studioClips_[static_cast<size_t>(ci)];
                c.gameVolPct = (c.gameVolPct > 0) ? 0 : 100;
                SyncStudioMediaState(false);
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        }
        case ui::BTN_STU_MIC_MUTE: {
            const bool useOv = (studioSelOverlay_ >= 0 && studioSelOverlay_ < static_cast<int>(studioOverlayClips_.size())) ||
                               (studioSelClip_ < 0 && studioClips_.empty() && !studioOverlayClips_.empty());
            if (useOv) {
                int oi = (studioSelOverlay_ >= 0 && studioSelOverlay_ < static_cast<int>(studioOverlayClips_.size())) ? studioSelOverlay_ : 0;
                if (oi < static_cast<int>(studioOverlayClips_.size())) {
                    studioSelOverlay_ = oi; studioSelClip_ = -1;
                    auto& c = studioOverlayClips_[static_cast<size_t>(oi)];
                    c.micVolPct = (c.micVolPct > 0) ? 0 : 100;
                    SyncStudioMediaState(false);
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
            } else if (!studioClips_.empty()) {
                int ci = (studioSelClip_ >= 0 && studioSelClip_ < static_cast<int>(studioClips_.size())) ? studioSelClip_ : 0;
                studioSelClip_ = ci; studioSelOverlay_ = -1;
                auto& c = studioClips_[static_cast<size_t>(ci)];
                c.micVolPct = (c.micVolPct > 0) ? 0 : 100;
                SyncStudioMediaState(false);
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        }
        case ui::BTN_STU_MUS_FADEIN:
            if (studioSelMusic_ >= 0 && studioSelMusic_ < static_cast<int>(studioMusic_.size())) {
                studioMusic_[static_cast<size_t>(studioSelMusic_)].fadeIn = !studioMusic_[static_cast<size_t>(studioSelMusic_)].fadeIn;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        case ui::BTN_STU_MUS_FADEOUT:
            if (studioSelMusic_ >= 0 && studioSelMusic_ < static_cast<int>(studioMusic_.size())) {
                studioMusic_[static_cast<size_t>(studioSelMusic_)].fadeOut = !studioMusic_[static_cast<size_t>(studioSelMusic_)].fadeOut;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        case ui::BTN_STU_FX_TYPE:
            if (studioSelFx_ >= 0 && studioSelFx_ < static_cast<int>(studioTransitions_.size())) {
                auto& fx = studioTransitions_[static_cast<size_t>(studioSelFx_)];
                int cur = 0;
                for (int i = 0; i < kNumStudioFxPresets; ++i) {
                    if (kStudioFxPresets[i].type == fx.type) { cur = i; break; }
                }
                fx.type = kStudioFxPresets[(cur + 1) % kNumStudioFxPresets].type;
                SyncStudioFxOverlay();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        case ui::BTN_STU_FX_DUR:
            if (studioSelFx_ >= 0 && studioSelFx_ < static_cast<int>(studioTransitions_.size())) {
                auto& fx = studioTransitions_[static_cast<size_t>(studioSelFx_)];
                if (fx.durationSec < 0.40) fx.durationSec = 0.45;
                else if (fx.durationSec < 0.60) fx.durationSec = 0.65;
                else if (fx.durationSec < 0.85) fx.durationSec = 0.90;
                else if (fx.durationSec < 1.15) fx.durationSec = 1.20;
                else fx.durationSec = 0.30;
                SyncStudioFxOverlay();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        case ui::BTN_STU_FX_TO_PH:
            if (studioSelFx_ >= 0 && studioSelFx_ < static_cast<int>(studioTransitions_.size())) {
                studioTransitions_[static_cast<size_t>(studioSelFx_)].timelineSec = studioPlayheadSec_;
                SyncStudioFxOverlay();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        case ui::BTN_STU_FRM_SET_START:
            if (studioSelFrame_ >= 0 && studioSelFrame_ < static_cast<int>(studioFrames_.size())) {
                auto& fr = studioFrames_[static_cast<size_t>(studioSelFrame_)];
                fr.startSec = std::max(0.0, std::min(fr.endSec - 0.25, studioPlayheadSec_));
                SyncStudioVideoFrameRect();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        case ui::BTN_STU_FRM_SET_END:
            if (studioSelFrame_ >= 0 && studioSelFrame_ < static_cast<int>(studioFrames_.size())) {
                auto& fr = studioFrames_[static_cast<size_t>(studioSelFrame_)];
                fr.endSec = std::max(fr.startSec + 0.25, std::min(std::max(1.0, StudioTotalDuration()), studioPlayheadSec_));
                SyncStudioVideoFrameRect();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        case ui::BTN_STU_FRM_RESET:
            if (studioSelFrame_ >= 0 && studioSelFrame_ < static_cast<int>(studioFrames_.size())) {
                studioFrames_.erase(studioFrames_.begin() + studioSelFrame_);
                studioSelFrame_ = -1;
                if (!studioClips_.empty()) studioSelClip_ = 0;
                SyncStudioVideoFrameRect();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        case ui::BTN_STU_ZOOM_IN:
            studioPxPerSec_ = std::min(kStudioMaxPxPerSec, studioPxPerSec_ * 1.30);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return true;
        case ui::BTN_STU_ZOOM_OUT:
            studioPxPerSec_ = std::max(kStudioMinPxPerSec, studioPxPerSec_ / 1.30);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return true;
        case ui::BTN_STU_ZOOM_FIT: {
            RECT cli{}; GetClientRect(hwnd_, &cli);
            StudioFitZoomToView(cli.right, cli.bottom);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return true;
        }
    }
    return false;
}
