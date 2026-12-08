// tls-certificate-table.h — CoreRTC (Step C1.25): the ONE certificate table that the TLS
// Certificate Management cluster, the TLS Client Management cluster and Push AV share.
//
// The SDK's reference delegates each made a table of their own (over the same storage);
// here one object, so that it can be replaced in one place — by a table whose client key
// never leaves the chip's key store (the split architecture: the key stays where the
// upload happens).

#pragma once

#include <app/clusters/tls-certificate-management-server/CertificateTableImpl.h>

// Made at first use (the delegates are static objects built before main()).
chip::app::Clusters::Tls::CertificateTableImpl & PushAvCertificateTable();
