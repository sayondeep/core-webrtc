// pushav-clip-recorder.h — Step C1.25a: connectedhomeip's PushAVClipRecorder as
// PushAVTransport uses it (examples/camera-app/linux/include/pushav-clip-recorder.h),
// with OUR inside.
//
// Upstream: FFmpeg muxes to files in /tmp, a worker thread watches for finished segments
// and hands them to the uploader. Here: one CLIP of the recording that PushAVUploader
// holds on the camera side (wr::recorder: frames in, CMAF uploads out, no files).
//
// How PushAVTransport uses this class, and what each use becomes:
//
//   new PushAVClipRecorder(...)        nothing yet
//   mClipInfo.mSessionNumber = N       (written by the transport before Start)
//   Start()                            begin_clip(length, tag): session N, a keyframe asked for
//   PushPacket(data, ...)              push_frame() — and a longer mMotionDetectedDurationS
//                                      (the transport writes it on a new trigger) → extend_clip()
//   the clip reaches its length        clip_ended → mDeinitializeRecorder = true; the transport
//                                      sees it with the next packet and destroys this object
//   Abort()   [ours: on Inactive]      abort_clip(): stop now, cancel uploads
//   EndSession() [ours: 5 min split]   end_clip(), and no PushTransportEnd
//   ~PushAVClipRecorder → Stop()       end_clip() if still running; PushTransportEnd
//                                      (NotifyTransportStopped, on Matter's thread)

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <string>

#include <app/clusters/push-av-stream-transport-server/PushAVStreamTransportCluster.h>

#include "uploader/pushav-uploader.h"

// The two FFmpeg names PushAVTransport uses, without FFmpeg.
enum AVCodecID
{
    AV_CODEC_ID_NONE = 0,
    AV_CODEC_ID_H264 = 27,
    AV_CODEC_ID_OPUS = 86076,
};
struct AVRational
{
    int num;
    int den;
};

class PushAVClipRecorder : public PushAVUploader::ClipListener
{
public:
    // ---- upstream's interface (the fields PushAVTransport reads and writes) ----
    struct ClipInfoStruct
    {
        bool mHasVideo                  = false;
        bool mHasAudio                  = false;
        int64_t mClipStartPTS           = 0;
        uint64_t mSessionNumber         = 0;
        uint32_t mMaxClipDurationS      = 0;
        uint16_t mInitialDurationS      = 0;
        uint16_t mAugmentationDurationS = 0;
        uint16_t mChunkDurationMs       = 0;
        uint16_t mSegmentDurationMs     = 0;
        uint16_t mBlindDurationS        = 0;
        uint16_t mPreRollLengthMs       = 0;
        uint16_t mElapsedTimeS          = 0;
        std::string mOutputPath;
        std::string mTrackName;
        std::string mUrl;
        int mTriggerType = 0;
        std::chrono::steady_clock::time_point mActivationTime;
        uint16_t mMotionDetectedDurationS         = 0;
        uint16_t mPreviousMotionDetectedDurationS = 0;
        uint8_t mCMAFInterface                    = 0; // CoreRTC: Matter's CMAFInterfaceEnum (upstream: always DASH)
    };

    struct AudioInfoStruct
    {
        uint64_t mChannelLayout  = 0;
        int mChannels            = 0;
        AVCodecID mAudioCodecId  = AV_CODEC_ID_NONE;
        int mSampleRate          = 0;
        int mBitRate             = 0;
        int mAudioInputStreamId  = 0;
        int mAudioOutputStreamId = 0;
        AVRational mAudioTimeBase{ 0, 1 };
        std::string mAudioStreamName;
    };

    struct VideoInfoStruct
    {
        AVCodecID mVideoCodecId  = AV_CODEC_ID_NONE;
        int mWidth               = 0;
        int mHeight              = 0;
        int mFrameRate           = 0;
        int mVideoInputStreamId  = 0;
        int mVideoOutputStreamId = 0;
        uint32_t mBitRate        = 0;
        AVRational mVideoTimeBase{ 0, 1 };
        std::string mVideoStreamName;
    };

    PushAVClipRecorder(ClipInfoStruct & aClipInfo, AudioInfoStruct & aAudioInfo, VideoInfoStruct & aVideoInfo,
                       PushAVUploader * aUploader);
    ~PushAVClipRecorder() override;

    void Start();
    void Stop();
    // timestampMs: as upstream. The exact capture time, the keyframe flag and the frame counter
    // come beside it (push_av_context.h: current_frame()).
    void PushPacket(const uint8_t * data, size_t size, int64_t timestampMs, bool isVideo);

    void SetOnStopCallback(std::function<void()> cb) { mOnStopCallback = std::move(cb); }
    void SetPushAvStreamTransportServer(chip::app::Clusters::PushAvStreamTransportServer * server)
    {
        mPushAvStreamTransportServer = server;
    }
    void SetConnectionInfo(uint16_t connectionID, chip::app::Clusters::PushAvStreamTransport::TransportTriggerTypeEnum triggerType,
                           chip::Optional<chip::app::Clusters::PushAvStreamTransport::TriggerActivationReasonEnum> reasonType)
    {
        mConnectionID = connectionID;
        mTriggerType  = triggerType;
        mReasonType   = reasonType;
    }

    std::atomic<bool> mDeinitializeRecorder{ false }; ///< the clip is over: the transport destroys this object
    ClipInfoStruct mClipInfo;

    void SetRecorderStatus(bool status) { mRunning = status; }
    bool GetRecorderStatus() { return mRunning; }
    void SetFabricIndex(chip::FabricIndex fabricIndex) { mFabricIndex = fabricIndex; }

    // ---- ours ----
    // SetTransportStatus Inactive: stop NOW (Recorder::abort_clip). The object is destroyed next.
    void Abort();
    // The session's five minutes are over, the transport goes on with a new session: this one is
    // closed properly, and no PushTransportEnd is sent for it.
    void EndSession();

    // PushAVUploader::ClipListener — the recorders' thread.
    void OnClipStarted(const std::string & how) override;
    void OnClipEnded(const std::string & why) override;

private:
    int64_t WantedLengthMs() const;

    std::atomic<bool> mRunning{ false };
    AudioInfoStruct mAudioInfo;
    VideoInfoStruct mVideoInfo;
    std::function<void()> mOnStopCallback;
    PushAVUploader * mUploader;

    uint16_t mConnectionID                                                          = 0;
    chip::FabricIndex mFabricIndex                                                  = 0;
    chip::app::Clusters::PushAvStreamTransportServer * mPushAvStreamTransportServer = nullptr;
    chip::app::Clusters::PushAvStreamTransport::TransportTriggerTypeEnum mTriggerType =
        chip::app::Clusters::PushAvStreamTransport::TransportTriggerTypeEnum::kUnknownEnumValue;
    chip::Optional<chip::app::Clusters::PushAvStreamTransport::TriggerActivationReasonEnum> mReasonType;

    std::atomic<bool> mClipEnded{ false }; // the recorder said so (or it never began)
    bool mClipClosed  = false;             // we ended or aborted it ourselves
    bool mNoEndEvent  = false;             // EndSession(): no PushTransportEnd
    int64_t mLengthMs = -1;                // the length the recorder was last told
};
