// Setup-only access to private reference structures. Datapath source is copied
// unchanged to the build directory; all send/receive/queue code remains native.
#include "platform_internal.h"

#ifdef __linux__
void BaseBenchmarkFeatureSupport(CXPLAT_DATAPATH* Datapath);
#define CxPlatDataPathCalculateFeatureSupport BaseBenchmarkFeatureSupport
#include "datapath_epoll.c"
#undef CxPlatDataPathCalculateFeatureSupport

void CxPlatDataPathCalculateFeatureSupport(CXPLAT_DATAPATH* Datapath);

void BaseBenchmarkFeatureSupport(CXPLAT_DATAPATH* Datapath) {
  CxPlatDataPathCalculateFeatureSupport(Datapath);
  // Configure the ordinary mmsg comparison before pool sizes are calculated.
  // GSO/GRO results must be measured as a separate, equally configured group.
  Datapath->Features &= ~(CXPLAT_DATAPATH_FEATURE_SEND_SEGMENTATION |
                          CXPLAT_DATAPATH_FEATURE_RECV_COALESCING);
}
#else
#include "datapath_kqueue.c"
#endif

int BaseBenchmarkMsQuicFd(CXPLAT_SOCKET* Socket) {
  return Socket->SocketContexts[0].SocketFd;
}

// The UDP-only target never invokes crypto. These are the host startup hooks
// required by platform_posix.c (the reference supports host-provided stub TLS).
QUIC_STATUS CxPlatCryptInitialize(void) { return QUIC_STATUS_SUCCESS; }

void CxPlatCryptUninitialize(void) {}
