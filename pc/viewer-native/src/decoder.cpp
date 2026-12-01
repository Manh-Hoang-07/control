#include "decoder.h"

#include <codecapi.h>
#include <d3d11_4.h>
#include <mfapi.h>
#include <mferror.h>
#include <wmcodecdsp.h>

#include "util.h"

using Microsoft::WRL::ComPtr;

namespace rv {

namespace {
// CLSID của bộ giải mã H.264 tích hợp sẵn trong Windows (CMSH264DecoderMFT).
const GUID kClsidH264Decoder = {0x62CE7E72, 0x4C71, 0x4D20, {0xB1, 0x5D, 0x45, 0x28, 0x31, 0xA8, 0x7D, 0x9D}};
}  // namespace

H264Decoder::~H264Decoder() {
    shutdown();
}

void H264Decoder::shutdown() {
    if (mft_ && started_) {
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    }
    started_ = false;
    mft_.Reset();
    manager_.Reset();
    width_ = height_ = 0;
}

bool H264Decoder::init(ID3D11Device* device) {
    shutdown();
    HRESULT hr = CoCreateInstance(kClsidH264Decoder, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&mft_));
    if (FAILED(hr)) {
        log("Không tạo được bộ giải mã H.264 (0x%08lx)", static_cast<unsigned long>(hr));
        return false;
    }

    ComPtr<ID3D11Multithread> mt;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&mt)))) mt->SetMultithreadProtected(TRUE);

    UINT token = 0;
    hr = MFCreateDXGIDeviceManager(&token, &manager_);
    if (SUCCEEDED(hr)) hr = manager_->ResetDevice(device, token);
    if (FAILED(hr)) {
        log("Không tạo được DXGI device manager (0x%08lx)", static_cast<unsigned long>(hr));
        shutdown();
        return false;
    }

    ComPtr<IMFAttributes> attrs;
    if (SUCCEEDED(mft_->GetAttributes(&attrs)) && attrs) {
        attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
        attrs->SetUINT32(CODECAPI_AVLowLatencyMode, TRUE);
        UINT32 aware = 0;
        attrs->GetUINT32(MF_SA_D3D11_AWARE, &aware);
        if (!aware) log("Cảnh báo: bộ giải mã không báo D3D11-aware");
    }
    ComPtr<ICodecAPI> codec;
    if (SUCCEEDED(mft_.As(&codec))) {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_BOOL;
        v.boolVal = VARIANT_TRUE;
        codec->SetValue(&CODECAPI_AVLowLatencyMode, &v);
    }

    hr = mft_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(manager_.Get()));
    if (FAILED(hr)) {
        log("Bộ giải mã không nhận D3D manager (0x%08lx)", static_cast<unsigned long>(hr));
        shutdown();
        return false;
    }

    ComPtr<IMFMediaType> in;
    MFCreateMediaType(&in);
    in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    hr = mft_->SetInputType(0, in.Get(), 0);
    if (FAILED(hr)) {
        log("SetInputType thất bại (0x%08lx)", static_cast<unsigned long>(hr));
        shutdown();
        return false;
    }
    if (!configureOutput()) {
        shutdown();
        return false;
    }
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    started_ = true;
    sampleTime_ = 0;
    return true;
}

bool H264Decoder::configureOutput() {
    for (DWORD i = 0;; ++i) {
        ComPtr<IMFMediaType> type;
        HRESULT hr = mft_->GetOutputAvailableType(0, i, &type);
        if (FAILED(hr)) {
            log("Bộ giải mã không có định dạng đầu ra NV12 (0x%08lx)", static_cast<unsigned long>(hr));
            return false;
        }
        GUID sub{};
        type->GetGUID(MF_MT_SUBTYPE, &sub);
        if (sub != MFVideoFormat_NV12) continue;
        if (FAILED(mft_->SetOutputType(0, type.Get(), 0))) continue;
        UINT32 w = 0, h = 0;
        if (SUCCEEDED(MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &w, &h))) {
            width_ = static_cast<int>(w);
            height_ = static_cast<int>(h);
        }
        break;
    }
    MFT_OUTPUT_STREAM_INFO info{};
    if (SUCCEEDED(mft_->GetOutputStreamInfo(0, &info))) {
        providesSamples_ =
            (info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
    }
    if (!providesSamples_) {
        log("Bộ giải mã không xuất frame dạng texture GPU (không có DXVA?)");
        return false;
    }
    return true;
}

bool H264Decoder::decode(const std::byte* data, size_t size, const FrameFn& onFrame) {
    if (!mft_ || size == 0) return mft_ != nullptr;

    ComPtr<IMFMediaBuffer> buffer;
    if (FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(size), &buffer))) return true;
    BYTE* dst = nullptr;
    if (FAILED(buffer->Lock(&dst, nullptr, nullptr))) return true;
    std::memcpy(dst, data, size);
    buffer->Unlock();
    buffer->SetCurrentLength(static_cast<DWORD>(size));

    ComPtr<IMFSample> sample;
    MFCreateSample(&sample);
    sample->AddBuffer(buffer.Get());
    sample->SetSampleTime(sampleTime_);
    sample->SetSampleDuration(333333);
    sampleTime_ += 333333;

    HRESULT hr = mft_->ProcessInput(0, sample.Get(), 0);
    if (hr == MF_E_NOTACCEPTING) {
        drain(onFrame);
        hr = mft_->ProcessInput(0, sample.Get(), 0);
    }
    if (FAILED(hr)) {
        log("ProcessInput lỗi (0x%08lx)", static_cast<unsigned long>(hr));
        return false;
    }
    return drain(onFrame);
}

bool H264Decoder::drain(const FrameFn& onFrame) {
    for (;;) {
        MFT_OUTPUT_DATA_BUFFER out{};
        DWORD status = 0;
        HRESULT hr = mft_->ProcessOutput(0, 1, &out, &status);
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return true;
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (out.pEvents) out.pEvents->Release();
            if (!configureOutput()) return false;
            continue;
        }
        if (FAILED(hr)) {
            log("ProcessOutput lỗi (0x%08lx)", static_cast<unsigned long>(hr));
            if (out.pSample) out.pSample->Release();
            if (out.pEvents) out.pEvents->Release();
            return false;
        }
        ComPtr<IMFSample> sample;
        sample.Attach(out.pSample);
        if (out.pEvents) out.pEvents->Release();
        if (!sample) continue;

        // Kích thước hiển thị hiện tại (đã cắt bỏ phần đệm 1088 → 1080).
        ComPtr<IMFMediaType> cur;
        if (SUCCEEDED(mft_->GetOutputCurrentType(0, &cur))) {
            UINT32 w = 0, h = 0;
            if (SUCCEEDED(MFGetAttributeSize(cur.Get(), MF_MT_FRAME_SIZE, &w, &h)) && w && h) {
                width_ = static_cast<int>(w);
                height_ = static_cast<int>(h);
            }
        }
        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(sample->GetBufferByIndex(0, &buf))) continue;
        ComPtr<IMFDXGIBuffer> dxgi;
        if (FAILED(buf.As(&dxgi))) continue;
        ComPtr<ID3D11Texture2D> tex;
        UINT sub = 0;
        if (FAILED(dxgi->GetResource(IID_PPV_ARGS(&tex))) || FAILED(dxgi->GetSubresourceIndex(&sub))) continue;
        ++frames_;
        if (onFrame) onFrame(tex.Get(), sub, width_, height_);
    }
}

}  // namespace rv
