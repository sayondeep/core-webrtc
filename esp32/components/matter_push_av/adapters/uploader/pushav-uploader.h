// pushav-uploader.h — Step C1.25a: connectedhomeip's PushAVUploader as PushAVTransport
// uses it (examples/camera-app/linux/include/uploader/pushav-uploader.h), with OUR inside.
//
// Upstream: a thread with libcurl that uploads the files FFmpeg wrote. Here: one RECORDING
// on the camera side (wr::recorder::RecorderControl) — a recorder with Matter's profile and
// ONE TLS + HTTP/2 connection — for as long as the transport is Active. PushAVTransport
// makes this object on Active and destroys it on Inactive; each PushAVClipRecorder (a clip)
// records through it.

#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "recorder/recorder_control.h"

class PushAVUploader
{
public:
    // ---- upstream's interface ----
    typedef struct CertificatesPathInfo
    {
        std::string mRootCert;
        std::string mDevCert;
        std::string mDevKey;
    } PushAVCertPath;

    typedef struct CertificatesInfo
    {
        std::vector<uint8_t> mRootCertBuffer;
        std::vector<uint8_t> mClientCertBuffer;
        std::vector<uint8_t> mClientKeyBuffer;
        std::vector<std::vector<uint8_t>> mIntermediateCertBuffer;
    } PushAVCertBuffer;

    PushAVUploader();
    ~PushAVUploader();

    void Start() {} // the recording opens with its first clip: only then its settings are known
    void Stop() {}
    // PushAVTransport's "busy" (> 0). The spec: Busy while "the transport is currently
    // uploading" — uploads not yet answered, on a connection that is up or being set up. A
    // recording that failed, or that waits to reconnect to a server that is gone, is not
    // uploading: the transport can be modified or deallocated meanwhile.
    size_t GetUploadQueueSize();

    void setCertificateBuffer(const PushAVCertBuffer & certBuffer) { mCertBuffer = certBuffer; }
    void setCertificatePath(const PushAVCertPath & certPath) { mCertPath = certPath; }
    void setStreamIdNameMap(const std::vector<std::string> & streamIdNameMap) { mStreamIdNameMap = streamIdNameMap; }

    // ---- ours: what PushAVClipRecorder (adapters/) records through ----

    // Told on the recorders' thread, under a lock that ForgetClip() also takes.
    class ClipListener
    {
    public:
        virtual ~ClipListener()                             = default;
        virtual void OnClipStarted(const std::string & how) = 0;
        virtual void OnClipEnded(const std::string & why)   = 0;
    };

    struct ClipSettings
    {
        std::string url;
        uint8_t cmafInterface    = 0; // Matter's CMAFInterfaceEnum
        uint16_t segmentMs       = 4000;
        uint16_t chunkMs         = 0;
        std::string videoName    = "video";
        uint64_t sessionNumber   = 1;
        int64_t lengthMs         = -1; // -1: until it is ended
        uint16_t connectionID    = 0;
    };

    // A clip begins: the recording is opened (first clip, or the settings changed), the clip is
    // asked for. False: this cannot record (no video, no recorders).
    bool BeginClip(const ClipSettings & settings, ClipListener * listener);
    void ExtendClip(int64_t lengthMs);
    void EndClip();   // its last segment, the closing manifests
    void AbortClip(); // now: queued uploads dropped, running ones cancelled, the closing manifests
    void ForgetClip(ClipListener * listener); // no call to `listener` after this returns
    bool PushVideo(const uint8_t * data, size_t size, int64_t captureUs, bool keyframe, int64_t index);

private:
    void Open(const ClipSettings & settings);
    void Close();
    void OnEvent(const wr::recorder::Event & e);
    static std::string Key(const ClipSettings & s);

    PushAVCertPath mCertPath;
    PushAVCertBuffer mCertBuffer;
    std::vector<std::string> mStreamIdNameMap;

    std::atomic<wr::recorder::RecorderControl::Id> mRecording{ 0 };
    std::string mOpenKey;                   // the settings the recording was opened with
    std::shared_ptr<std::atomic<uint64_t>> mSession; // the next clip's session number (read by the profile)
    uint16_t mConnectionID = 0;
    std::atomic<bool> mFailed{ false };     // the recording failed: the next clip opens a new one
    std::atomic<bool> mConnecting{ false }; // its connection is up or being set up (connection events)

    std::mutex mListenerMutex;
    ClipListener * mListener = nullptr;
    uint64_t mTag            = 0; // of the listener's clip
    uint64_t mNextTag        = 1;
};
