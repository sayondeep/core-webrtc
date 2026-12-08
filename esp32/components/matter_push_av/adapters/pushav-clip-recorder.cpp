// pushav-clip-recorder.cpp — Step C1.25a. See pushav-clip-recorder.h.

#include "pushav-clip-recorder.h"

#include <cinttypes>

#include <lib/support/logging/CHIPLogging.h>
#include <platform/PlatformManager.h>

#include "push_av_context.h"

using namespace chip::app::Clusters::PushAvStreamTransport;

namespace {

// For a frame that came without its flags: is there an IDR slice (NAL type 5) in this Annex B?
bool HasIdr(const uint8_t * data, size_t size)
{
    for (size_t i = 0; i + 3 < size; i++)
    {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1)
        {
            const uint8_t type = data[i + 3] & 0x1f;
            if (type == 5)
            {
                return true;
            }
            if (type == 1)
            {
                return false; // a non-IDR slice: the picture data has begun
            }
            i += 3;
        }
    }
    return false;
}

} // namespace

PushAVClipRecorder::PushAVClipRecorder(ClipInfoStruct & aClipInfo, AudioInfoStruct & aAudioInfo, VideoInfoStruct & aVideoInfo,
                                       PushAVUploader * aUploader) :
    mClipInfo(aClipInfo),
    mAudioInfo(aAudioInfo), mVideoInfo(aVideoInfo), mUploader(aUploader)
{
    ChipLogProgress(Camera, "PushAVClipRecorder initialized for Track name: %s", mClipInfo.mTrackName.c_str());
}

PushAVClipRecorder::~PushAVClipRecorder()
{
    // As upstream: a recorder destroyed while "running" stops, which sends PushTransportEnd.
    if (GetRecorderStatus())
    {
        Stop();
    }
    if (mUploader != nullptr)
    {
        mUploader->ForgetClip(this); // waits for a listener call that is running
    }
}

// From the clip's first keyframe. A continuous trigger (2) records until it is stopped.
// Upstream: mMotionDetectedDurationS - mElapsedTimeS (+ pre-roll: C1.21, not yet).
int64_t PushAVClipRecorder::WantedLengthMs() const
{
    if (mClipInfo.mTriggerType == static_cast<int>(TransportTriggerTypeEnum::kContinuous))
    {
        return -1;
    }
    const int64_t seconds = static_cast<int64_t>(mClipInfo.mMotionDetectedDurationS) - mClipInfo.mElapsedTimeS;
    return seconds > 0 ? seconds * 1000 : 0;
}

void PushAVClipRecorder::Start()
{
    if (GetRecorderStatus())
    {
        ChipLogError(Camera, "ERROR: Recording is already running. Stop before starting again");
        return;
    }
    SetRecorderStatus(true);

    if (mClipInfo.mHasAudio)
    {
        ChipLogError(Camera, "PushAV[%u]: audio is not recorded yet (the clip has video only)", mConnectionID);
    }
    mLengthMs = WantedLengthMs();
    bool ok   = mUploader != nullptr && mClipInfo.mHasVideo && mLengthMs != 0;
    if (ok)
    {
        PushAVUploader::ClipSettings s;
        s.url           = mClipInfo.mUrl;
        s.cmafInterface = mClipInfo.mCMAFInterface;
        s.segmentMs     = mClipInfo.mSegmentDurationMs ? mClipInfo.mSegmentDurationMs : 4000;
        s.chunkMs       = mClipInfo.mChunkDurationMs;
        s.videoName     = mVideoInfo.mVideoStreamName.empty() ? "video" : mVideoInfo.mVideoStreamName;
        s.sessionNumber = mClipInfo.mSessionNumber;
        s.lengthMs      = mLengthMs;
        s.connectionID  = mConnectionID;
        ok              = mUploader->BeginClip(s, this);
    }
    if (!ok)
    {
        ChipLogError(Camera, "PushAV[%u]: this clip cannot be recorded (video: %d, length: %" PRId64 " ms)", mConnectionID,
                     mClipInfo.mHasVideo, mLengthMs);
        mClipEnded            = true;
        mDeinitializeRecorder = true; // the transport ends it with the next packet
        return;
    }
    ChipLogProgress(Camera, "Recording started for sessionID: %" PRIu64 " Track name: %s", mClipInfo.mSessionNumber,
                    mClipInfo.mTrackName.c_str());
}

void PushAVClipRecorder::Abort()
{
    if (GetRecorderStatus() && !mClipClosed && mUploader != nullptr)
    {
        mClipClosed = true;
        mUploader->AbortClip();
    }
}

void PushAVClipRecorder::EndSession()
{
    mNoEndEvent = true;
}

void PushAVClipRecorder::Stop()
{
    mDeinitializeRecorder = true;
    if (!GetRecorderStatus())
    {
        ChipLogError(Camera, "Error recording is not running");
        return;
    }
    SetRecorderStatus(false);

    // The clip, if it still runs: its last segment and the closing manifests.
    if (!mClipClosed && !mClipEnded && mUploader != nullptr)
    {
        mClipClosed = true;
        mUploader->EndClip();
    }

    // PushTransportEnd, on Matter's thread (upstream starts a thread for it and takes the stack lock).
    if (mPushAvStreamTransportServer != nullptr && !mNoEndEvent)
    {
        struct Work
        {
            chip::app::Clusters::PushAvStreamTransportServer * server;
            uint16_t connectionID;
            TransportTriggerTypeEnum triggerType;
        };
        auto * work = new Work{ mPushAvStreamTransportServer, mConnectionID, mTriggerType };
        CHIP_ERROR err = chip::DeviceLayer::PlatformMgr().ScheduleWork(
            [](intptr_t arg) {
                auto * w = reinterpret_cast<Work *>(arg);
                w->server->NotifyTransportStopped(w->connectionID, w->triggerType);
                delete w;
            },
            reinterpret_cast<intptr_t>(work));
        if (err != CHIP_NO_ERROR)
        {
            delete work;
        }
    }
    if (mOnStopCallback)
    {
        mOnStopCallback();
    }
    ChipLogProgress(Camera, "Recording stopped for sessionID: %" PRIu64 " Track name: %s", mClipInfo.mSessionNumber,
                    mClipInfo.mTrackName.c_str());
}

void PushAVClipRecorder::PushPacket(const uint8_t * data, size_t size, int64_t timestampMs, bool isVideo)
{
    if (!GetRecorderStatus() || !isVideo || mClipEnded || mClipClosed || mUploader == nullptr)
    {
        return;
    }
    // A new trigger made the clip longer (the transport wrote mMotionDetectedDurationS).
    const int64_t wanted = WantedLengthMs();
    if (wanted != mLengthMs)
    {
        ChipLogProgress(Camera, "PushAV[%u] clip length %" PRId64 " -> %" PRId64 " ms", mConnectionID, mLengthMs, wanted);
        mLengthMs = wanted;
        mUploader->ExtendClip(wanted);
    }
    const matter_push_av_camera::FrameMeta & meta = matter_push_av_camera::current_frame();
    if (meta.data == data)
    {
        mUploader->PushVideo(data, size, meta.capture_us, meta.keyframe, meta.index);
    }
    else
    {
        mUploader->PushVideo(data, size, timestampMs * 1000, HasIdr(data, size), -1);
    }
}

void PushAVClipRecorder::OnClipStarted(const std::string &) {}

void PushAVClipRecorder::OnClipEnded(const std::string &)
{
    mClipEnded            = true;
    mDeinitializeRecorder = true; // the transport sees it with the next packet (CanSendPacketsToRecorder)
}
