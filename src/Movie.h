// Movie — Media Foundation で 動画を 1枚ずつ BGRA に デコードする (KuroMP4.cpp / KuroScreen.cpp 共用)
#pragma once
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <string>
#include <vector>
#include <mutex>
#include <algorithm>
void LOG(const char* fmt, ...);
std::string U8(const std::wstring& w);

struct Movie
{
    IMFSourceReader* rd = nullptr;
    UINT32 w = 0, h = 0;          // output size
    LONG stride = 0;              // output default stride (bytes, may be negative)
    UINT32 fpsN = 30, fpsD = 1;
    LONGLONG dur100ns = 0;
    LONG frames = 0;
    LONG curIdx = -1;             // index of frame in cur
    std::vector<BYTE> cur;        // top-down BGRA w*h*4
    bool eof = false;
    LONG endIdx = -1;             // last frame the decoder actually delivered before end-of-stream (-1 = unknown)
    std::mutex mx;

    LONG IdxOf(LONGLONG t) const { return (LONG)((t * (LONGLONG)fpsN + (LONGLONG)fpsD * 5000000) / ((LONGLONG)fpsD * 10000000)); }
    LONGLONG TimeOf(LONG i) const { return (LONGLONG)i * fpsD * 10000000 / fpsN; }

    bool Open(const std::wstring& path)
    {
        IMFAttributes* at = nullptr;
        MFCreateAttributes(&at, 2);
        at->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
        HRESULT hr = MFCreateSourceReaderFromURL(path.c_str(), at, &rd);
        at->Release();
        if (FAILED(hr)) { LOG("MFCreateSourceReaderFromURL failed %08X", hr); return false; }
        rd->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
        rd->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
        IMFMediaType* mt = nullptr;
        MFCreateMediaType(&mt);
        mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        hr = rd->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, mt);
        mt->Release();
        if (FAILED(hr)) { LOG("SetCurrentMediaType RGB32 failed %08X", hr); return false; }
        IMFMediaType* out = nullptr;
        rd->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &out);
        MFGetAttributeSize(out, MF_MT_FRAME_SIZE, &w, &h);
        MFGetAttributeRatio(out, MF_MT_FRAME_RATE, &fpsN, &fpsD);
        UINT32 st = 0;
        if (SUCCEEDED(out->GetUINT32(MF_MT_DEFAULT_STRIDE, &st))) stride = (LONG)st; else stride = (LONG)w * 4;
        out->Release();
        if (w == 0 || h == 0 || w > 16384 || h > 16384) { LOG("bad frame size %ux%u", w, h); return false; }
        if (fpsN == 0 || fpsD == 0) { fpsN = 30; fpsD = 1; }
        PROPVARIANT pv; PropVariantInit(&pv);
        if (SUCCEEDED(rd->GetPresentationAttribute((DWORD)MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &pv))) dur100ns = (LONGLONG)pv.uhVal.QuadPart;
        PropVariantClear(&pv);
        frames = std::max<LONG>(1, IdxOf(dur100ns));
        cur.assign((size_t)w * h * 4, 0);
        LOG("open %s : %ux%u fps %u/%u dur %.3fs frames %ld stride %ld", U8(path).c_str(), w, h, fpsN, fpsD, dur100ns / 1e7, frames, stride);
        return w > 0 && h > 0;
    }
    ~Movie() { if (rd) rd->Release(); }

    // read next decoded frame into cur; returns its index or -1 on eof/error
    LONG ReadNext()
    {
        for (;;) {
            DWORD si = 0, fl = 0; LONGLONG ts = 0; IMFSample* s = nullptr;
            HRESULT hr = rd->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &si, &fl, &ts, &s);
            if (FAILED(hr)) { LOG("ReadSample failed %08X", hr); eof = true; return -1; }
            if (fl & MF_SOURCE_READERF_ENDOFSTREAM) {
                if (s) s->Release();
                eof = true;
                if (curIdx >= 0 && curIdx > endIdx) { endIdx = curIdx; LOG("end of video at frame %ld (length %ld)", endIdx, frames); }
                return -1;
            }
            if (fl & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
                IMFMediaType* out = nullptr;
                if (SUCCEEDED(rd->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &out))) {
                    UINT32 nw = 0, nh = 0; MFGetAttributeSize(out, MF_MT_FRAME_SIZE, &nw, &nh);
                    UINT32 st = 0; if (SUCCEEDED(out->GetUINT32(MF_MT_DEFAULT_STRIDE, &st))) stride = (LONG)st;
                    LOG("media type changed %ux%u stride %ld", nw, nh, stride);
                    out->Release();
                }
            }
            if (!s) continue;
            IMFMediaBuffer* b = nullptr;
            s->ConvertToContiguousBuffer(&b);
            s->Release();
            if (!b) continue;
            BYTE* p = nullptr; DWORD len = 0;
            b->GetCurrentLength(&len);                     // contiguous buffer: total bytes
            IMF2DBuffer* b2 = nullptr;
            LONG pitch = stride;
            bool locked2d = false, locked = false;
            if (SUCCEEDED(b->QueryInterface(IID_PPV_ARGS(&b2))) && SUCCEEDED(b2->Lock2D(&p, &pitch))) locked2d = true;
            else if (SUCCEEDED(b->Lock(&p, nullptr, &len))) locked = true;
            if (p && (locked2d || locked) && pitch != 0) {
                // never read past the decoded buffer (a broken/odd file may decode smaller than expected)
                size_t ap = (size_t)(pitch < 0 ? -(LONGLONG)pitch : pitch);
                size_t rowsAvail = len ? (size_t)len / ap : 0;
                size_t rows = std::min<size_t>(h, rowsAvail);
                // plain Lock() with a negative stride gives the buffer start (= bottom row): move p to the top row
                if (locked && pitch < 0 && rowsAvail > 0) p += (rowsAvail - 1) * ap;
                size_t bytes = std::min<size_t>((size_t)w * 4, ap);
                // with a negative pitch p points at the first (top) row and rows go upward in memory
                for (size_t y = 0; y < rows; ++y) {
                    const BYTE* src = pitch >= 0 ? p + y * ap : p - y * ap;
                    memcpy(&cur[y * (size_t)w * 4], src, bytes);
                }
                if (rows < h) LOG("short frame: %zu of %u rows (len %lu pitch %ld)", rows, h, len, pitch);
            } else LOG("buffer lock failed");
            if (locked2d) b2->Unlock2D(); else if (locked) b->Unlock();
            if (b2) b2->Release();
            b->Release();
            curIdx = IdxOf(ts);
            return curIdx;
        }
    }

    // make cur hold frame idx (or the closest decodable one)
    void Seek(LONG idx)
    {
        if (idx < 0) idx = 0;
        if (idx >= frames) idx = frames - 1;
        // past the last real frame (the container length can be a frame or two longer than what decodes):
        // keep showing the last frame instead of re-decoding from the keyframe on every request
        if (endIdx >= 0 && idx > endIdx) idx = endIdx;
        if (idx == curIdx) return;
        if (idx > curIdx && idx - curIdx <= 45 && !eof) {          // short forward: just decode
            while (curIdx < idx) if (ReadNext() < 0) break;
            return;
        }
        PROPVARIANT pv; PropVariantInit(&pv);
        pv.vt = VT_I8; pv.hVal.QuadPart = TimeOf(idx);
        HRESULT hr = rd->SetCurrentPosition(GUID_NULL, pv);
        PropVariantClear(&pv);
        if (FAILED(hr)) LOG("SetCurrentPosition failed %08X", hr);
        eof = false; curIdx = -1;
        LONG got;
        int guard = 0;
        do { got = ReadNext(); } while (got >= 0 && got < idx && ++guard < 100000);
    }
};
