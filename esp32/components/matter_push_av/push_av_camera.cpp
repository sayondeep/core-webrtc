// push_av_camera.cpp — Step C1.25a. See include/push_av_camera.h.

#include "push_av_camera.h"

#include <atomic>
#include <mutex>
#include <vector>

#include <esp_log.h>
#include <esp_netif_sntp.h>
#include <lib/support/Span.h>

#include "adapters/push_av_context.h"
#include "clusters/push-av-stream-transport/push-av-stream-manager.h"
#include "media-controller.h"
#include "tls/tls-certificate-management-instance.h"
#include "tls/tls-certificate-table.h"
#include "tls/tls-client-management-instance.h"

namespace matter_push_av_camera {

namespace {

const char * TAG = "push_av";

// connectedhomeip's MediaController for ONE encoder: every registered transport that is
// recording gets every frame. (Upstream's routes several streams by their stream ID; which
// allocated stream maps to which encoder setting is Step 41's question.)
class OneEncoderMediaController : public MediaController
{
public:
    std::function<void(bool)> frames_wanted;

    void RegisterTransport(Transport * transport, const std::vector<uint16_t> & videoStreams,
                           const std::vector<uint16_t> & audioStreams) override
    {
        size_t count;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            mConnections.push_back(Connection{ transport, videoStreams, audioStreams });
            count  = mConnections.size();
            mCount = count;
        }
        if (count == 1 && frames_wanted)
        {
            frames_wanted(true);
        }
    }

    // Waits for a frame that is being handed to the transport: it may be destroyed afterwards.
    void UnregisterTransport(Transport * transport) override
    {
        size_t count;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            for (auto it = mConnections.begin(); it != mConnections.end();)
            {
                it = it->transport == transport ? mConnections.erase(it) : it + 1;
            }
            count  = mConnections.size();
            mCount = count;
        }
        if (count == 0 && frames_wanted)
        {
            frames_wanted(false);
        }
    }

    Transport * GetTransportForVideoStream(uint16_t videoStreamID) override
    {
        std::lock_guard<std::mutex> lock(mMutex);
        for (const Connection & c : mConnections)
        {
            for (uint16_t id : c.videoStreams)
            {
                if (id == videoStreamID)
                {
                    return c.transport;
                }
            }
        }
        return nullptr;
    }

    Transport * GetTransportForAudioStream(uint16_t audioStreamID) override
    {
        std::lock_guard<std::mutex> lock(mMutex);
        for (const Connection & c : mConnections)
        {
            for (uint16_t id : c.audioStreams)
            {
                if (id == audioStreamID)
                {
                    return c.transport;
                }
            }
        }
        return nullptr;
    }

    void DistributeVideo(const uint8_t * data, size_t size, uint16_t videoStreamID, int64_t timestamp) override
    {
        if (mCount == 0)
        {
            return; // no transport: nothing is locked, nothing is looked at
        }
        std::lock_guard<std::mutex> lock(mMutex);
        for (const Connection & c : mConnections)
        {
            if (c.transport->CanSendVideo())
            {
                c.transport->SendVideo(chip::ByteSpan(data, size), timestamp, videoStreamID);
            }
        }
    }

    void DistributeAudio(const uint8_t *, size_t, uint16_t, int64_t) override {} // audio: C1.28

    void SetPreRollLength(Transport *, uint16_t) override {} // pre-roll: C1.21

    // No lock here: PushAVTransport calls this while it holds its recorder mutex, and
    // DistributeVideo takes that mutex while holding ours. (There is no sink state to reset: a
    // clip begins at a keyframe the recorder asks for.)
    void ResetTransportSinkState(Transport *) override {}

private:
    std::mutex mMutex;
    std::vector<Connection> mConnections;
    std::atomic<size_t> mCount{ 0 };
};

// Upstream's manager, plus: when esp-matter hands it the cluster's server (which exists only from
// then on), the server learns where TLS endpoints and certificates are looked up. AllocatePushTransport
// then checks the TLSEndpointID there and hands the endpoint's certificates to the manager (SetTLSCerts).
class CameraPushAvManager : public chip::app::Clusters::PushAvStreamTransport::PushAvStreamTransportManager
{
public:
    CameraPushAvManager()
    {
        // At boot, a stored transport's certificates: what the cluster does in AllocatePushTransport.
        mLoadTLSCertsForRestore = [this](chip::FabricIndex fabric, uint16_t tlsEndpointID) {
            using namespace chip::app::Clusters;
            bool found = false;
            CHIP_ERROR err = TlsClientManagementCommandDelegate::GetInstance().FindProvisionedEndpointByID(
                chip::kRootEndpointId, fabric, tlsEndpointID, [&](auto & endpoint) -> CHIP_ERROR {
                    auto rootBuffer   = std::make_unique<chip::PersistenceBuffer<CHIP_CONFIG_TLS_PERSISTED_ROOT_CERT_BYTES>>();
                    auto clientBuffer = std::make_unique<chip::PersistenceBuffer<CHIP_CONFIG_TLS_PERSISTED_CLIENT_CERT_BYTES>>();
                    VerifyOrReturnError(rootBuffer && clientBuffer, CHIP_ERROR_NO_MEMORY);
                    Tls::CertificateTable::BufferedRootCert root(*rootBuffer);
                    Tls::CertificateTable::BufferedClientCert client(*clientBuffer);
                    VerifyOrReturnError(!endpoint.ccdid.IsNull(), CHIP_ERROR_NOT_FOUND);  // no client certificate
                    ReturnErrorOnFailure(PushAvCertificateTable().GetRootCertificateEntry(fabric, endpoint.caid, root));
                    ReturnErrorOnFailure(PushAvCertificateTable().GetClientCertificateEntry(fabric, endpoint.ccdid.Value(), client));
                    SetTLSCerts(client, root);
                    found = true;
                    return CHIP_NO_ERROR;
                });
            return err == CHIP_NO_ERROR && found;
        };
    }

    // The cluster restores its stored connections while the server starts — BEFORE the TLS clusters
    // open their stores (seen on the P4: "the certificates of TLS endpoint 37 not found"). Restore on
    // the Matter task's next turn: every cluster is up then, and no controller has connected yet.
    CHIP_ERROR PersistentAttributesLoadedCallback() override
    {
        CHIP_ERROR err = chip::DeviceLayer::PlatformMgr().ScheduleWork(
            [](intptr_t self) {
                (void) reinterpret_cast<CameraPushAvManager *>(self)->PushAvStreamTransportManager::PersistentAttributesLoadedCallback();
            },
            reinterpret_cast<intptr_t>(this));
        if (err != CHIP_NO_ERROR)
        {
            return PushAvStreamTransportManager::PersistentAttributesLoadedCallback();  // at once, as upstream
        }
        return CHIP_NO_ERROR;
    }

    void SetPushAvStreamTransportServer(chip::app::Clusters::PushAvStreamTransportServer * server) override
    {
        PushAvStreamTransportManager::SetPushAvStreamTransportServer(server);
        if (server != nullptr)
        {
            server->SetTLSClientManagementDelegate(&chip::app::Clusters::TlsClientManagementCommandDelegate::GetInstance());
            server->SetTLSCertificateManagementDelegate(
                &chip::app::Clusters::TlsCertificateManagementCommandDelegate::GetInstance());
        }
    }
};

Context * gContext = nullptr;
OneEncoderMediaController gMediaController;
CameraPushAvManager gManager;

} // namespace

Context * context()
{
    return gContext;
}

wr::recorder::RecorderControl * start_recorders()
{
    static std::mutex mutex;
    std::lock_guard<std::mutex> lock(mutex);
    Context * ctx = gContext;
    if (ctx == nullptr)
    {
        return nullptr;
    }
    if (ctx->control == nullptr)
    {
        wr::recorder::LocalRecorders::Options ro;
        ro.core               = ctx->options.core;
        ro.on_keyframe_needed = ctx->options.request_keyframe;
        auto local            = std::make_unique<wr::recorder::LocalRecorders>(ro);
        ctx->control          = local.get();
        ctx->local            = std::move(local);
        ESP_LOGI(TAG, "recorders' thread started (core %d)", ctx->options.core);
    }
    return ctx->control;
}

} // namespace matter_push_av_camera

chip::app::Clusters::Tls::CertificateTableImpl & PushAvCertificateTable()
{
    static chip::app::Clusters::Tls::CertificateTableImpl table;
    return table;
}

namespace matter_push_av_camera {

void start_clock()
{
    static std::atomic<bool> started{ false };
    if (started.exchange(true))
    {
        return;
    }
    // Two names and one address (time.google.com's), in case DNS is what fails. The answer sets
    // the system clock; Matter's GetClock_RealTime() reads it from then on.
    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(
        3, ESP_SNTP_SERVER_LIST("pool.ntp.org", "time.google.com", "216.239.35.0"));
    config.sync_cb = [](struct timeval * tv) {
        ESP_LOGI(TAG, "clock set by SNTP: %lld (UTC seconds)", static_cast<long long>(tv->tv_sec));
    };
    const esp_err_t err = esp_netif_sntp_init(&config);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "SNTP: %s", esp_err_to_name(err));
    }
}

FrameMeta & current_frame()
{
    static thread_local FrameMeta meta;
    return meta;
}

bool add(esp_matter::endpoint_t * endpoint, CameraDeviceInterface * camera, Options options)
{
    if (gContext != nullptr || endpoint == nullptr || camera == nullptr)
    {
        return false;
    }
    auto * ctx   = new Context;
    ctx->options = std::move(options);
    gContext     = ctx; // the recorders: start_recorders(), at the first recording

    gMediaController.frames_wanted = ctx->options.frames_wanted;
    gManager.Init();
    gManager.SetMediaController(&gMediaController);
    gManager.SetCameraDevice(camera);

    // The two TLS clusters, on the root endpoint (the spec puts them there): where a controller
    // provisions the root certificate, the client certificate (the device makes the key and a CSR)
    // and the endpoint a transport names. The SDK's reference delegates over one certificate table.
    esp_matter::endpoint_t * root = esp_matter::endpoint::get(chip::kRootEndpointId);
    esp_matter::cluster::tls_certificate_management::config_t certificates;
    // The spec's minimum, which the SDK's cluster insists on (it aborts below 5); esp-matter's
    // default for this attribute is 2 — found on the P4 as a reboot loop.
    certificates.max_root_certificates   = 5;
    certificates.max_client_certificates = 5;
    esp_matter::cluster::tls_client_management::config_t endpoints;
    if (root == nullptr ||
        esp_matter::cluster::tls_certificate_management::create(root, &certificates, esp_matter::CLUSTER_FLAG_SERVER) == nullptr ||
        esp_matter::cluster::tls_client_management::create(root, &endpoints, esp_matter::CLUSTER_FLAG_SERVER) == nullptr)
    {
        ESP_LOGE(TAG, "could not create the TLS clusters on the root endpoint");
        return false;
    }
    chip::app::Clusters::InitializeTlsCertificateManagement();
    chip::app::Clusters::InitializeTlsClientManagement();

    esp_matter::cluster::push_av_stream_transport::config_t config;
    config.delegate = &gManager; // connected by esp-matter when the cluster's server starts
    if (esp_matter::cluster::push_av_stream_transport::create(endpoint, &config, esp_matter::CLUSTER_FLAG_SERVER) == nullptr)
    {
        ESP_LOGE(TAG, "could not create the Push AV Stream Transport cluster");
        return false;
    }
    ESP_LOGI(TAG, "Push AV Stream Transport: encoder %u.%03u fps, %u bit/s, a keyframe every %u ms",
             unsigned(ctx->options.encoder.fps_milli / 1000), unsigned(ctx->options.encoder.fps_milli % 1000),
             unsigned(ctx->options.encoder.bitrate), unsigned(ctx->options.encoder.keyframe_interval_ms));
    return true;
}

void video_frame(const uint8_t * annex_b, size_t size, int64_t capture_us, bool keyframe, int64_t index)
{
    if (gContext == nullptr)
    {
        return;
    }
    FrameMeta & meta = current_frame();
    meta             = FrameMeta{ annex_b, capture_us, keyframe, index };
    gMediaController.DistributeVideo(annex_b, size, 0, capture_us / 1000);
    meta.data = nullptr;
}

} // namespace matter_push_av_camera
