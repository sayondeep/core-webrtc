// pushav-uploader.cpp — Step C1.25a. See pushav-uploader.h.

#include "pushav-uploader.h"

#include <algorithm>
#include <cinttypes>

#include <lib/support/logging/CHIPLogging.h>

#include "matter_profile.h"
#include "push_av_context.h"

using namespace matter_push_av_camera;
using wr::recorder::Event;
using wr::recorder::EventType;
using wr::recorder::RecorderControl;

namespace {
constexpr int64_t kCloseWaitMs = 5000; // what a closed recording may still take for its last uploads
} // namespace

PushAVUploader::PushAVUploader() : mSession(std::make_shared<std::atomic<uint64_t>>(1)) {}

PushAVUploader::~PushAVUploader()
{
    Close();
}

std::string PushAVUploader::Key(const ClipSettings & s)
{
    return s.url + "|" + std::to_string(s.cmafInterface) + "|" + std::to_string(s.segmentMs) + "|" + std::to_string(s.chunkMs) +
        "|" + s.videoName;
}

void PushAVUploader::Close()
{
    Context * ctx                    = context();
    const RecorderControl::Id id     = mRecording.exchange(0);
    if (ctx == nullptr || ctx->control == nullptr || id == 0)
    {
        return;
    }
    // After this no event of the recording comes; its last uploads finish in the background.
    ctx->control->close(id, kCloseWaitMs);
    mOpenKey.clear();
}

void PushAVUploader::Open(const ClipSettings & s)
{
    Context * ctx = context();
    RecorderControl::Recording r;
    r.config.url = s.url;
    r.config.upload.resend_budget = ctx->options.resend_budget;
    if (ctx->options.keyframes_at_segments)
    {
        r.config.keyframe_every_ms = s.segmentMs;
        r.config.keyframe_lead_ms  = ctx->options.keyframe_lead_ms;
    }

    // TLS: what the transport's TLS endpoint names in the TLS clusters — PushAVTransport got it from
    // the manager (SetTLSCert) and gave it to us. Nothing else: without it the recording fails with
    // the TLS layer's own message (no trust roots).
    if (!mCertBuffer.mRootCertBuffer.empty())
    {
        r.config.upload.tls.trust_roots = { mCertBuffer.mRootCertBuffer };
    }
    if (!mCertBuffer.mClientCertBuffer.empty() && !mCertBuffer.mClientKeyBuffer.empty())
    {
        wr::tls::Identity identity;
        identity.certificate         = mCertBuffer.mClientCertBuffer;
        identity.intermediates       = mCertBuffer.mIntermediateCertBuffer;
        identity.key.der             = mCertBuffer.mClientKeyBuffer;
        r.config.upload.tls.identity = identity;
    }
    ChipLogProgress(Camera, "PushAV[%u] TLS: root %u bytes, client certificate %u bytes, %u intermediates", s.connectionID,
                    static_cast<unsigned>(mCertBuffer.mRootCertBuffer.size()),
                    static_cast<unsigned>(mCertBuffer.mClientCertBuffer.size()),
                    static_cast<unsigned>(mCertBuffer.mIntermediateCertBuffer.size()));

    // Matter's profile: its names, its manifests — and the session numbers PushAVTransport gives
    // (they are in its events), one session per clip.
    matter_push_av::TransportConfig m;
    m.options.interface = s.cmafInterface == 1   ? matter_push_av::CmafInterface::interface2_dash
                          : s.cmafInterface == 2 ? matter_push_av::CmafInterface::interface2_hls
                                                 : matter_push_av::CmafInterface::interface1;
    m.options.segment_duration_ms = s.segmentMs;
    m.options.chunk_duration_ms   = s.chunkMs;
    m.split_by_time               = false;
    m.reference_server            = ctx->options.reference_server;
    m.upstream_style              = ctx->options.upstream_style;
    m.upstream_nominal            = ctx->options.upstream_nominal;
    // With keyframes asked for at the boundaries: a segment starts only at a keyframe within 1.5
    // frames of its grid point — or within the lead, so the asked-for one always counts even if the
    // encoder answers faster than expected (an early cut is then caught by the MPD's own check).
    if (ctx->options.keyframes_at_segments && ctx->options.encoder.fps_milli)
        m.early_keyframe_ms = std::max(uint32_t(1500000u / ctx->options.encoder.fps_milli),
                                       uint32_t(ctx->options.keyframe_lead_ms));
    auto session                  = mSession;
    r.config.producer             = matter_push_av::producer_factory(m, {}, [session] { return session->load(); });

    wr::recorder::VideoTrack t;
    t.name                 = s.videoName;
    t.fps_milli            = ctx->options.encoder.fps_milli;
    t.bitrate              = ctx->options.encoder.bitrate;
    t.keyframe_interval_ms = ctx->options.encoder.keyframe_interval_ms;
    r.tracks.push_back(t);

    mConnectionID = s.connectionID;
    mFailed       = false;
    mConnecting   = false;
    mOpenKey      = Key(s);
    mRecording    = ctx->control->open(std::move(r), [this](RecorderControl::Id, const Event & e) { OnEvent(e); });
    ChipLogProgress(Camera, "PushAV[%u] recording opened: %s (interface %u, segments %u ms)", mConnectionID, s.url.c_str(),
                    s.cmafInterface, s.segmentMs);
}

bool PushAVUploader::BeginClip(const ClipSettings & s, ClipListener * listener)
{
    Context * ctx = context();
    if (start_recorders() == nullptr)
    {
        ChipLogError(Camera, "PushAV: the recorders are not initialized");
        return false;
    }
    // ModifyPushTransport may have changed the settings while this object lived on.
    // ... or the recording failed (a refused upload, wrong settings): a new one for this clip.
    if (mRecording != 0 && (mOpenKey != Key(s) || mFailed))
    {
        Close();
    }
    if (mRecording == 0)
    {
        Open(s);
    }
    uint64_t tag;
    {
        std::lock_guard<std::mutex> lock(mListenerMutex);
        tag       = mNextTag++;
        mTag      = tag;
        mListener = listener;
    }
    mSession->store(s.sessionNumber); // read when the clip's first keyframe comes
    ctx->control->begin_clip(mRecording, s.lengthMs, tag);
    ChipLogProgress(Camera, "PushAV[%u] clip %" PRIu64 " asked for: session %" PRIu64 ", length %" PRId64 " ms", mConnectionID,
                    tag, s.sessionNumber, s.lengthMs);
    return true;
}

void PushAVUploader::ExtendClip(int64_t lengthMs)
{
    if (mRecording != 0)
    {
        context()->control->extend_clip(mRecording, lengthMs);
    }
}

void PushAVUploader::EndClip()
{
    if (mRecording != 0)
    {
        context()->control->end_clip(mRecording);
    }
}

void PushAVUploader::AbortClip()
{
    if (mRecording != 0)
    {
        context()->control->abort_clip(mRecording);
    }
}

void PushAVUploader::ForgetClip(ClipListener * listener)
{
    std::lock_guard<std::mutex> lock(mListenerMutex);
    if (mListener == listener)
    {
        mListener = nullptr;
    }
}

bool PushAVUploader::PushVideo(const uint8_t * data, size_t size, int64_t captureUs, bool keyframe, int64_t index)
{
    Context * ctx = context();
    const RecorderControl::Id id = mRecording;
    if (ctx == nullptr || ctx->local == nullptr || id == 0)
    {
        return false;
    }
    return ctx->local->push_frame(id, 0, data, size, captureUs, keyframe, index);
}

size_t PushAVUploader::GetUploadQueueSize()
{
    Context * ctx = context();
    const RecorderControl::Id id = mRecording;
    if (ctx == nullptr || ctx->local == nullptr || id == 0 || mFailed || !mConnecting)
    {
        return 0;
    }
    return static_cast<size_t>(ctx->local->stats(id).pending_uploads);
}

// The recorders' thread.
void PushAVUploader::OnEvent(const Event & e)
{
    switch (e.type)
    {
    case EventType::clip_started:
    case EventType::clip_ended: {
        ChipLogProgress(Camera, "PushAV[%u] clip %" PRIu64 " %s: %s", mConnectionID, e.tag,
                        e.type == EventType::clip_started ? "started" : "ended", e.text.c_str());
        std::lock_guard<std::mutex> lock(mListenerMutex);
        if (mListener != nullptr && e.tag == mTag)
        {
            if (e.type == EventType::clip_started)
            {
                mListener->OnClipStarted(e.text);
            }
            else
            {
                mListener->OnClipEnded(e.text);
            }
        }
        break;
    }
    case EventType::connection:
        ChipLogProgress(Camera, "PushAV[%u] connection %s", mConnectionID, e.text.c_str());
        // "connecting", "connected: ...", "waiting: ...", "failed: ...", "idle"
        mConnecting = e.text.rfind("connect", 0) == 0;
        break;
    case EventType::uploaded:
        if (e.status / 100 == 2)
        {
            ChipLogProgress(Camera, "PushAV[%u] uploaded %s: %d (attempt %d)", mConnectionID, e.path.c_str(), e.status,
                            e.attempt);
        }
        else
        {
            ChipLogError(Camera, "PushAV[%u] %s refused: %d (attempt %d)", mConnectionID, e.path.c_str(), e.status, e.attempt);
        }
        break;
    case EventType::lost:
        ChipLogError(Camera, "PushAV[%u] lost %s: %s", mConnectionID, e.path.c_str(), e.text.c_str());
        break;
    case EventType::dropped:
        ChipLogError(Camera, "PushAV[%u] %" PRIu64 " frames dropped: %s", mConnectionID, e.count, e.text.c_str());
        break;
    case EventType::problem:
        ChipLogError(Camera, "PushAV[%u] problem: %s", mConnectionID, e.text.c_str());
        break;
    case EventType::failed: {
        ChipLogError(Camera, "PushAV[%u] recording failed: %s", mConnectionID, e.text.c_str());
        mFailed = true;
        // The clip cannot go on: told as its end, so the transport finishes it (PushTransportEnd).
        std::lock_guard<std::mutex> lock(mListenerMutex);
        if (mListener != nullptr)
        {
            mListener->OnClipEnded("failed: " + e.text);
        }
        break;
    }
    case EventType::stopped:
        break;
    }
}
