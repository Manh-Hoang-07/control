#include "encoder.h"

#include <codecapi.h>
#include <mferror.h>
#include <strmif.h>

#include <cstring>

#include "config.h"
#include "log.h"

namespace rd {

// ---------- callback nhận sự kiện bất đồng bộ từ MFT ----------

class H264Encoder::EventCallback : public IMFAsyncCallback {
public:
    explicit EventCallback(H264Encoder* owner) : owner_(owner) {}

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFAsyncCallback)) {
            *ppv = static_cast<IMFAsyncCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
    STDMETHODIMP_(ULONG) Release() override {
        const ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }
    STDMETHODIMP GetParameters(DWORD*, DWORD*) override { return E_NOTIMPL; }

    STDMETHODIMP Invoke(IMFAsyncResult* result) override {
        std::lock_guard lock(mutex_);
        if (!owner_) return S_OK;
        ComPtr<IMFMediaEvent> event;
        HRESULT hr = owner_->eventGen_->EndGetEvent(result, &event);
        if (FAILED(hr)) {
            if (hr != MF_E_SHUTDOWN) owner_->onEventError(hr);
            return S_OK;
        }
        owner_->onEvent(event.Get());
        if (!owner_->shuttingDown_) {
            hr = owner_->eventGen_->BeginGetEvent(this, nullptr);
            if (FAILED(hr) && hr != MF_E_SHUTDOWN) owner_->onEventError(hr);
        }
        return S_OK;
    }

    void detach() {
        std::lock_guard lock(mutex_);
        owner_ = nullptr;
    }

private:
    std::mutex mutex_;
    H264Encoder* owner_;
    std::atomic<ULONG> ref_{1};
};

namespace {

void setU32(ICodecAPI* codec, const GUID& key, UINT32 value, const char* name) {
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_UI4;
    v.ulVal = value;
    HRESULT hr = codec->SetValue(&key, &v);
    if (FAILED(hr)) log("  (encoder bỏ qua {}: {})", name, rd::hr(hr));
}

void setBool(ICodecAPI* codec, const GUID& key, bool value, const char* name) {
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_BOOL;
    v.boolVal = value ? VARIANT_TRUE : VARIANT_FALSE;
    HRESULT hr = codec->SetValue(&key, &v);
    if (FAILED(hr)) log("  (encoder bỏ qua {}: {})", name, rd::hr(hr));
}

// Một NAL trong bitstream Annex B: [begin, end) là payload (không gồm start code).
struct Nal {
    size_t begin;
    size_t end;
    uint8_t type;
};

std::vector<Nal> splitAnnexB(const std::vector<std::byte>& d) {
    std::vector<Nal> nals;
    auto isStart = [&](size_t i) {
        return i + 2 < d.size() && d[i] == std::byte{0} && d[i + 1] == std::byte{0} && d[i + 2] == std::byte{1};
    };
    size_t i = 0;
    while (i < d.size() && !isStart(i)) ++i;
    while (i < d.size()) {
        const size_t begin = i + 3;
        size_t j = begin;
        while (j < d.size() && !isStart(j)) ++j;
        // NAL luôn kết thúc bằng byte khác 0 (rbsp stop bit); các byte 0 cuối thuộc start code 4 byte kế tiếp.
        size_t end = j;
        while (end > begin && d[end - 1] == std::byte{0}) --end;
        if (begin < end) nals.push_back({begin, end, static_cast<uint8_t>(std::to_integer<uint8_t>(d[begin]) & 0x1F)});
        i = j;
    }
    return nals;
}

std::string nalTypes(const std::vector<Nal>& nals) {
    std::string s;
    for (const Nal& n : nals) {
        if (!s.empty()) s += ',';
        s += std::to_string(n.type);
    }
    return s;
}

// Sắp keyframe thành SPS, PPS rồi các NAL còn lại (bỏ AUD). VideoToolbox trên iOS chỉ tạo được định dạng
// video khi NAL đầu tiên là SPS và ngay sau là PPS; Chrome chấp nhận mọi thứ tự. Encoder phần cứng xuất
// kiểu "AUD/SEI, SPS, PPS, IDR" vì vậy chạy được trên web nhưng iOS bị màn đen.
std::vector<std::byte> normalizeKeyframe(const std::vector<std::byte>& frame,
                                         const std::vector<std::byte>& sequenceHeader, std::string& before,
                                         std::string& after) {
    const std::vector<Nal> nals = splitAnnexB(frame);
    const std::vector<Nal> header = splitAnnexB(sequenceHeader);
    before = nalTypes(nals);

    std::vector<std::byte> out;
    out.reserve(frame.size() + sequenceHeader.size() + 16);
    auto append = [&](const std::vector<std::byte>& src, const Nal& n) {
        static constexpr std::byte kStart[] = {std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}};
        out.insert(out.end(), std::begin(kStart), std::end(kStart));
        out.insert(out.end(), src.begin() + n.begin, src.begin() + n.end);
    };
    auto appendType = [&](const std::vector<std::byte>& src, const std::vector<Nal>& list, uint8_t type) {
        bool any = false;
        for (const Nal& n : list) {
            if (n.type == type) {
                append(src, n);
                any = true;
            }
        }
        return any;
    };

    // SPS/PPS lấy từ chính frame; thiếu thì lấy từ sequence header của media type.
    if (!appendType(frame, nals, 7)) appendType(sequenceHeader, header, 7);
    if (!appendType(frame, nals, 8)) appendType(sequenceHeader, header, 8);
    for (const Nal& n : nals) {
        if (n.type != 7 && n.type != 8 && n.type != 9) append(frame, n);
    }
    after = nalTypes(splitAnnexB(out));
    return out;
}

std::string friendlyName(IMFActivate* act) {
    WCHAR* name = nullptr;
    UINT32 len = 0;
    std::string result = "H.264 encoder";
    if (SUCCEEDED(act->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &name, &len)) && name) {
        result = toUtf8(name);
        CoTaskMemFree(name);
    }
    return result;
}

}  // namespace

// ---------- H264Encoder ----------

H264Encoder::~H264Encoder() {
    shutdown();
}

bool H264Encoder::init(ID3D11Device* device, LUID adapterLuid, const Params& params, std::function<void()> wake) {
    params_ = params;
    wake_ = std::move(wake);

    HRESULT hr = MFCreateDXGIDeviceManager(&resetToken_, dxgiManager_.ReleaseAndGetAddressOf());
    if (SUCCEEDED(hr)) hr = dxgiManager_->ResetDevice(device, resetToken_);
    if (FAILED(hr)) {
        log("MFCreateDXGIDeviceManager lỗi {}", rd::hr(hr));
        return false;
    }

    MFT_REGISTER_TYPE_INFO inInfo{MFMediaType_Video, MFVideoFormat_NV12};
    MFT_REGISTER_TYPE_INFO outInfo{MFMediaType_Video, MFVideoFormat_H264};
    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, &inInfo, &outInfo,
                   &activates, &count);
    if (FAILED(hr) || count == 0) {
        log("Không tìm thấy encoder H.264 phần cứng ({})", rd::hr(hr));
        return false;
    }

    bool ok = false;
    for (UINT32 i = 0; i < count && !ok; ++i) {
        // Encoder phải nằm trên cùng GPU với texture màn hình.
        LUID luid{};
        UINT32 size = 0;
        if (SUCCEEDED(activates[i]->GetBlob(MFT_ENUM_ADAPTER_LUID, reinterpret_cast<UINT8*>(&luid), sizeof(luid), &size)) &&
            (luid.LowPart != adapterLuid.LowPart || luid.HighPart != adapterLuid.HighPart)) {
            continue;
        }
        name_ = friendlyName(activates[i]);
        ComPtr<IMFTransform> mft;
        if (FAILED(activates[i]->ActivateObject(IID_PPV_ARGS(&mft)))) continue;
        if (configure(mft.Get())) {
            mft_ = mft;
            ok = true;
        } else {
            activates[i]->ShutdownObject();
        }
    }
    for (UINT32 i = 0; i < count; ++i) activates[i]->Release();
    CoTaskMemFree(activates);

    if (!ok) {
        log("Không khởi tạo được encoder phần cứng trên GPU đang chụp màn hình");
        return false;
    }

    hr = mft_.As(&eventGen_);
    if (FAILED(hr)) return false;
    callback_ = new EventCallback(this);
    hr = eventGen_->BeginGetEvent(callback_, nullptr);
    if (FAILED(hr)) {
        log("BeginGetEvent lỗi {}", rd::hr(hr));
        return false;
    }
    log("Encoder: {} {}x{} @{} fps, {} kbps (H.264 Constrained Baseline Level 5.0)",
        name_, params_.width, params_.height, params_.fps, params_.bitrateKbps);
    return true;
}

bool H264Encoder::configure(IMFTransform* mft) {
    ComPtr<IMFAttributes> attrs;
    if (FAILED(mft->GetAttributes(&attrs))) return false;
    UINT32 isAsync = 0;
    attrs->GetUINT32(MF_TRANSFORM_ASYNC, &isAsync);
    if (!isAsync) {
        log("  {} không phải encoder bất đồng bộ, bỏ qua", name_);
        return false;
    }
    attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
    attrs->SetUINT32(MF_LOW_LATENCY, TRUE);

    HRESULT hr = mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(dxgiManager_.Get()));
    if (FAILED(hr)) {
        log("  {} không nhận D3D11 device: {}", name_, rd::hr(hr));
        return false;
    }

    hr = mft->GetStreamIDs(1, &inputId_, 1, &outputId_);
    if (hr == E_NOTIMPL) {
        inputId_ = 0;
        outputId_ = 0;
    }

    const UINT32 bps = static_cast<UINT32>(params_.bitrateKbps) * 1000;
    ComPtr<ICodecAPI> codec;
    if (SUCCEEDED(mft->QueryInterface(IID_PPV_ARGS(&codec)))) {
        setU32(codec.Get(), CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR, "RateControlMode");
        setU32(codec.Get(), CODECAPI_AVEncCommonMeanBitRate, bps, "MeanBitRate");
        setU32(codec.Get(), CODECAPI_AVEncCommonBufferSize, bps / static_cast<UINT32>(params_.fps) * 4, "BufferSize");
        setBool(codec.Get(), CODECAPI_AVLowLatencyMode, true, "LowLatencyMode");
        setU32(codec.Get(), CODECAPI_AVEncMPVDefaultBPictureCount, 0, "BPictureCount");
        setU32(codec.Get(), CODECAPI_AVEncMPVGOPSize, static_cast<UINT32>(params_.fps) * 10, "GOPSize");
        setU32(codec.Get(), CODECAPI_AVEncCommonQualityVsSpeed, 33, "QualityVsSpeed");
    }

    // SDP advertises constrained baseline level 5.0; keep encoder output on the same profile/level.
    ComPtr<IMFMediaType> out;
    MFCreateMediaType(&out);
    out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    out->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    out->SetUINT32(MF_MT_AVG_BITRATE, bps);
    MFSetAttributeSize(out.Get(), MF_MT_FRAME_SIZE, params_.width, params_.height);
    MFSetAttributeRatio(out.Get(), MF_MT_FRAME_RATE, params_.fps, 1);
    MFSetAttributeRatio(out.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    out->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    out->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_ConstrainedBase);
    out->SetUINT32(MF_MT_MPEG2_LEVEL, eAVEncH264VLevel5);
    out->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    out->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    out->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    out->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    if (FAILED(mft->SetOutputType(outputId_, out.Get(), 0))) {
        log("  {} không nhận H.264 Constrained Baseline Level 5.0", name_);
        return false;
    }

    bool inputOk = false;
    for (DWORD i = 0;; ++i) {
        ComPtr<IMFMediaType> in;
        if (FAILED(mft->GetInputAvailableType(inputId_, i, &in))) break;
        GUID subtype{};
        in->GetGUID(MF_MT_SUBTYPE, &subtype);
        if (subtype != MFVideoFormat_NV12) continue;
        MFSetAttributeSize(in.Get(), MF_MT_FRAME_SIZE, params_.width, params_.height);
        MFSetAttributeRatio(in.Get(), MF_MT_FRAME_RATE, params_.fps, 1);
        in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        in->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
        in->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        hr = mft->SetInputType(inputId_, in.Get(), 0);
        if (SUCCEEDED(hr)) {
            inputOk = true;
            break;
        }
    }
    if (!inputOk) {
        log("  {} không nhận input NV12 {}x{}", name_, params_.width, params_.height);
        return false;
    }

    mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    return true;
}

void H264Encoder::onEvent(IMFMediaEvent* event) {
    {
        std::lock_guard lock(queueMutex_);
        queue_.emplace_back(event);
    }
    if (wake_) wake_();
}

void H264Encoder::onEventError(HRESULT hr) {
    log("Encoder: lỗi nhận sự kiện {}", rd::hr(hr));
    {
        std::lock_guard lock(queueMutex_);
        fatal_ = true;
    }
    if (wake_) wake_();
}

bool H264Encoder::processEvents(const std::function<void(EncodedFrame&&)>& onOutput) {
    std::deque<ComPtr<IMFMediaEvent>> events;
    {
        std::lock_guard lock(queueMutex_);
        if (fatal_) return false;
        events.swap(queue_);
    }
    for (auto& ev : events) {
        MediaEventType type = MEUnknown;
        ev->GetType(&type);
        HRESULT status = S_OK;
        ev->GetStatus(&status);
        if (FAILED(status)) {
            log("Encoder: sự kiện {} lỗi {}", static_cast<int>(type), rd::hr(status));
            return false;
        }
        if (type == METransformNeedInput) {
            ++needInput_;
        } else if (type == METransformHaveOutput) {
            if (!drainOutput(onOutput)) return false;
        }
    }
    return true;
}

bool H264Encoder::drainOutput(const std::function<void(EncodedFrame&&)>& onOutput) {
    MFT_OUTPUT_DATA_BUFFER out{};
    out.dwStreamID = outputId_;
    DWORD status = 0;
    HRESULT hr = mft_->ProcessOutput(0, 1, &out, &status);
    if (out.pEvents) out.pEvents->Release();

    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        ComPtr<IMFMediaType> type;
        if (SUCCEEDED(mft_->GetOutputAvailableType(outputId_, 0, &type))) mft_->SetOutputType(outputId_, type.Get(), 0);
        if (out.pSample) out.pSample->Release();
        return true;
    }
    if (FAILED(hr)) {
        if (out.pSample) out.pSample->Release();
        log("ProcessOutput lỗi {}", rd::hr(hr));
        return false;
    }
    if (!out.pSample) return true;

    ComPtr<IMFSample> sample;
    sample.Attach(out.pSample);

    EncodedFrame frame;
    sample->GetSampleTime(&frame.timestamp);
    UINT32 clean = 0;
    frame.keyframe = SUCCEEDED(sample->GetUINT32(MFSampleExtension_CleanPoint, &clean)) && clean;

    ComPtr<IMFMediaBuffer> buffer;
    if (FAILED(sample->ConvertToContiguousBuffer(&buffer))) return true;
    BYTE* data = nullptr;
    DWORD length = 0;
    if (FAILED(buffer->Lock(&data, nullptr, &length))) return true;
    frame.data.resize(length);
    std::memcpy(frame.data.data(), data, length);
    buffer->Unlock();

    if (sequenceHeader_.empty()) {
        ComPtr<IMFMediaType> type;
        UINT32 size = 0;
        if (SUCCEEDED(mft_->GetOutputCurrentType(outputId_, &type)) &&
            SUCCEEDED(type->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &size)) && size > 0) {
            sequenceHeader_.resize(size);
            type->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, reinterpret_cast<UINT8*>(sequenceHeader_.data()), size, nullptr);
        }
    }
    // Đảm bảo mỗi keyframe bắt đầu bằng SPS, PPS để bên nhận (nhất là iOS) giải mã được ngay khi vào giữa luồng.
    if (frame.keyframe) {
        std::string before, after;
        frame.data = normalizeKeyframe(frame.data, sequenceHeader_, before, after);
        if (keyframesLogged_ < 5) {
            ++keyframesLogged_;
            log("Keyframe NAL: [{}] -> [{}] ({} bytes)", before, after, frame.data.size());
        }
    }
    onOutput(std::move(frame));
    return true;
}

bool H264Encoder::submit(ID3D11Texture2D* nv12, int64_t timestamp, bool forceKeyframe) {
    if (needInput_ <= 0) return false;

    if (forceKeyframe) {
        ComPtr<ICodecAPI> codec;
        if (SUCCEEDED(mft_.As(&codec))) {
            VARIANT v;
            VariantInit(&v);
            v.vt = VT_UI4;
            v.ulVal = 1;
            codec->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &v);
        }
    }

    ComPtr<IMFMediaBuffer> buffer;
    HRESULT hr = MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), nv12, 0, FALSE, &buffer);
    if (FAILED(hr)) {
        log("MFCreateDXGISurfaceBuffer lỗi {}", rd::hr(hr));
        return false;
    }
    ComPtr<IMF2DBuffer> buffer2d;
    DWORD length = 0;
    if (SUCCEEDED(buffer.As(&buffer2d)) && SUCCEEDED(buffer2d->GetContiguousLength(&length))) buffer->SetCurrentLength(length);

    ComPtr<IMFSample> sample;
    MFCreateSample(&sample);
    sample->AddBuffer(buffer.Get());
    sample->SetSampleTime(timestamp);
    sample->SetSampleDuration(10'000'000LL / params_.fps);

    hr = mft_->ProcessInput(inputId_, sample.Get(), 0);
    if (FAILED(hr)) {
        log("ProcessInput lỗi {}", rd::hr(hr));
        return false;
    }
    --needInput_;
    return true;
}

void H264Encoder::setBitrate(int kbps) {
    if (!mft_) return;
    ComPtr<ICodecAPI> codec;
    if (SUCCEEDED(mft_.As(&codec))) {
        setU32(codec.Get(), CODECAPI_AVEncCommonMeanBitRate, static_cast<UINT32>(kbps) * 1000, "MeanBitRate");
    }
    params_.bitrateKbps = kbps;
}

void H264Encoder::shutdown() {
    shuttingDown_ = true;
    if (callback_) callback_->detach();
    if (mft_) {
        ComPtr<IMFShutdown> sd;
        if (SUCCEEDED(mft_.As(&sd))) sd->Shutdown();
    }
    if (callback_) {
        callback_->Release();
        callback_ = nullptr;
    }
    eventGen_.Reset();
    mft_.Reset();
    dxgiManager_.Reset();
}

}  // namespace rd
