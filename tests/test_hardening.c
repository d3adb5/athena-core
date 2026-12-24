// Upstream's December 2026 fixes on this fork's code (malformed packets, the end of a stream), and the Ares control
// messages 0x7A00/0x7A01 and port overrides beside them. Built without LC_DEBUG: the asserts would stop at the bad input.
#include "../src/Connection.c"
#include "../src/Rtsp.h"

#include <rs.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #x); exit(1); } } while (0)

bool parseSdpAttributeToUInt(const char* payload, const char* name, uint32_t* val);
bool parseSdpAttributeToInt(const char* payload, const char* name, int* val);

// Threads the linker's --wrap lets a test hold back or refuse
static bool holdThreads, refuseThreads;
static int heldCount, detachedCount;
static ThreadEntry heldEntry[2];
static void* heldContext[2];

int __real_PltCreateThread(const char* name, ThreadEntry entry, void* context, PLT_THREAD* thread);
int __wrap_PltCreateThread(const char* name, ThreadEntry entry, void* context, PLT_THREAD* thread) {
    if (refuseThreads) return -1;
    if (!holdThreads) return __real_PltCreateThread(name, entry, context, thread);
    CHECK(heldCount < 2);
    heldEntry[heldCount] = entry;
    heldContext[heldCount++] = context;
    return 0;
}
void __real_PltDetachThread(PLT_THREAD* thread);
void __wrap_PltDetachThread(PLT_THREAD* thread) {
    detachedCount++;
    if (!holdThreads && !refuseThreads) __real_PltDetachThread(thread);
}

static int firstCode, secondCode;
static void firstTerminated(int code) { firstCode = code; }
static void secondTerminated(int code) { secondCode = code; }

// A termination callback still pending when the next connection starts keeps its own listener and code
static void testTermination(void) {
    holdThreads = true;
    alreadyTerminated = ConnectionInterrupted = false;
    originalTerminationCallback = firstTerminated;
    ClInternalConnectionTerminated(11);
    ClInternalConnectionTerminated(12);
    CHECK(heldCount == 1);

    alreadyTerminated = false;
    originalTerminationCallback = secondTerminated;
    ClInternalConnectionTerminated(22);
    CHECK(heldCount == 2);
    heldEntry[0](heldContext[0]);
    heldEntry[1](heldContext[1]);
    CHECK(firstCode == 11 && secondCode == 22);

    // None while the client stops the stream
    alreadyTerminated = false;
    ConnectionInterrupted = true;
    ClInternalConnectionTerminated(33);
    CHECK(heldCount == 2);
    holdThreads = false;

    // A thread that never started isn't detached
    alreadyTerminated = ConnectionInterrupted = false;
    refuseThreads = true;
    detachedCount = 0;
    ClInternalConnectionTerminated(44);
    CHECK(detachedCount == 0);
    refuseThreads = false;
}

static void testArguments(void) {
    char ports[16];
    CHECK(!strcmp(LiGetStageName(-1), "unknown") && !strcmp(LiGetStageName(STAGE_MAX), "unknown"));
    CHECK(!strcmp(LiGetStageName(STAGE_MICROPHONE_STREAM_INIT), "microphone stream initialization"));
    CHECK(!LiGetHdrMetadata(NULL));
    memset(ports, 'x', sizeof(ports));
    LiStringifyPortFlags(ML_PORT_FLAG_ALL, ", ", ports, 0);
    CHECK(ports[0] == 'x');
    LiStringifyPortFlags(ML_PORT_FLAG_ALL, ", ", ports, sizeof(ports));
    CHECK(strlen(ports) == sizeof(ports) - 1);
    CHECK(PltGenerateRandomData(NULL, 0) && !PltGenerateRandomData(NULL, 4));
}

static void testRtsp(void) {
    const char* sdp = "a=x-ares-general.streamPause:1 \r\na=big:4294967296 \r\na=none: \r\na=max:0xFFFFFFFF \r\n"
                      "a=neg:-7 \r\na=low:-2147483649 \r\n";
    uint32_t u = 5;
    int i = 5;
    CHECK(parseSdpAttributeToUInt(sdp, "x-ares-general.streamPause", &u) && u == 1);
    CHECK(parseSdpAttributeToUInt(sdp, "max", &u) && u == UINT32_MAX);
    u = 5;
    CHECK(!parseSdpAttributeToUInt(sdp, "big", &u) && !parseSdpAttributeToUInt(sdp, "none", &u) && u == 5);
    CHECK(parseSdpAttributeToInt(sdp, "neg", &i) && i == -7);
    CHECK(!parseSdpAttributeToInt(sdp, "low", &i) && !parseSdpAttributeToInt(sdp, "big", &i) && i == -7);

    RTSP_MESSAGE message;
    char payload[] = "v=0";
    int length = 0;
    createRtspRequest(&message, NULL, 0, "ANNOUNCE", "streamid=video", "RTSP/1.0", 3, NULL, payload, 3);
    char* text = serializeRtspMessage(&message, &length);
    CHECK(text && length == (int)strlen(text) && !strcmp(text + length - 7, "\r\n\r\nv=0"));
    free(text);
    message.payloadLength = -1;
    CHECK(!serializeRtspMessage(&message, &length));
}

static void testAudio(void) {
    RTP_AUDIO_QUEUE queue;
    char bytes[sizeof(RTP_PACKET) + sizeof(AUDIO_FEC_HEADER)] = {0};
    PRTP_PACKET packet = (PRTP_PACKET)bytes;
    AudioPacketDuration = 5;
    RtpaInitializeQueue(&queue);
    packet->packetType = 97;
    packet->sequenceNumber = 4;
    RtpaAddPacket(&queue, packet, sizeof(*packet));
    CHECK(queue.stats.packetCountInvalid == 1 && queue.stats.packetCountAudio == 0);
    packet->packetType = 127;
    RtpaAddPacket(&queue, packet, sizeof(bytes));
    CHECK(queue.stats.packetCountFecInvalid == 1 && queue.stats.packetCountFec == 0);
    RtpaCleanupQueue(&queue);
}

static int videoLengths[4], videoCount;
void __wrap_queueRtpPacket(PRTPV_QUEUE_ENTRY entry) {
    CHECK(videoCount < 4);
    videoLengths[videoCount++] = entry->length;
    free(entry->packet);
}

static PRTP_PACKET videoPacket(unsigned frame, unsigned index, unsigned data, unsigned percentage, uint8_t flags) {
    char* bytes = calloc(1, StreamConfig.packetSize + MAX_RTP_HEADER_SIZE + sizeof(RTPV_QUEUE_ENTRY));
    PRTP_PACKET rtp = (PRTP_PACKET)bytes;
    rtp->header = 0x80 | FLAG_EXTENSION;
    rtp->sequenceNumber = 100 + index;
    rtp->timestamp = 9000;
    PNV_VIDEO_PACKET packet = (PNV_VIDEO_PACKET)(bytes + MAX_RTP_HEADER_SIZE);
    packet->frameIndex = frame;
    packet->streamPacketIndex = index << 8;
    packet->flags = flags;
    packet->fecInfo = (data << 22) | (index << 12) | (percentage << 4);
    return rtp;
}

static int addVideo(PRTP_VIDEO_QUEUE queue, PRTP_PACKET packet, int length) {
    int ret = RtpvAddPacket(queue, packet, length,
                            (PRTPV_QUEUE_ENTRY)((char*)packet + StreamConfig.packetSize + MAX_RTP_HEADER_SIZE));
    if (ret != RTPF_RET_QUEUED) free(packet);
    return ret;
}

static void testVideo(void) {
    RTP_VIDEO_QUEUE queue;
    StreamConfig.packetSize = 1024;

    // 200 data + 100 parity shards: more than Reed-Solomon can hold; a frame without parity may be larger
    RtpvInitializeQueue(&queue);
    CHECK(addVideo(&queue, videoPacket(1, 0, 200, 50, FLAG_SOF), 1040) == RTPF_RET_REJECTED);
    CHECK(queue.stats.packetCountFecInvalid == 1);
    CHECK(addVideo(&queue, videoPacket(1, 0, 300, 0, FLAG_SOF), 1040) == RTPF_RET_QUEUED);
    RtpvCleanupQueue(&queue);

    // The host sends 512-byte packets though 1024 were asked for: the recovered one is as long as the others
    const int length = 512 + MAX_RTP_HEADER_SIZE;
    PRTP_PACKET shards[4];
    for (int i = 0; i < 3; i++) {
        shards[i] = videoPacket(1, i, 3, 33, FLAG_CONTAINS_PIC_DATA | (i == 0 ? FLAG_SOF : 0) | (i == 2 ? FLAG_EOF : 0));
        memset((char*)shards[i] + 64, 0x10 + i, length - 64);
    }
    shards[3] = videoPacket(1, 3, 3, 33, 0);
    RtpvInitializeQueue(&queue);
    reed_solomon* rs = reed_solomon_new(3, 1);
    CHECK(rs && !reed_solomon_encode(rs, (uint8_t**)shards, 4, length));
    reed_solomon_release(rs);
    PRTP_PACKET header = videoPacket(1, 3, 3, 33, 0);
    memcpy(shards[3], header, MAX_RTP_HEADER_SIZE);
    PNV_VIDEO_PACKET parity = (PNV_VIDEO_PACKET)((char*)shards[3] + MAX_RTP_HEADER_SIZE);
    PNV_VIDEO_PACKET plain = (PNV_VIDEO_PACKET)((char*)header + MAX_RTP_HEADER_SIZE);
    parity->frameIndex = plain->frameIndex;
    parity->multiFecBlocks = 0;
    parity->fecInfo = plain->fecInfo;
    free(header);
    free(shards[1]);
    CHECK(addVideo(&queue, shards[0], length) == RTPF_RET_QUEUED);
    CHECK(addVideo(&queue, shards[2], length) == RTPF_RET_QUEUED);
    CHECK(addVideo(&queue, shards[3], length) == RTPF_RET_QUEUED);
    CHECK(videoCount == 3);
    for (int i = 0; i < videoCount; i++) CHECK(videoLengths[i] == length);
    RtpvCleanupQueue(&queue);
}

static void testPortOverrides(void) {
    PORT_OVERRIDES overrides = {0};
    uint16_t port = 47999;
    overrides.control = 40010;
    LiSetPortOverrides(&overrides);
    applyPortOverride("Control", &port, PortOverrides.control);
    CHECK(port == 40010);
    applyPortOverride("Video", &port, PortOverrides.video);
    CHECK(port == 40010);
    LiSetPortOverrides(NULL);
    CHECK(PortOverrides.control == 0);
}

// The host's end of the control stream, on loopback
static ENetHost* host;
static ENetPeer* hostPeer;
static PPLT_CRYPTO_CONTEXT hostEncrypt, hostDecrypt;
static atomic_bool hostStop, hostSendCurtain, hostSendTermination;
static atomic_int pauseState;
static atomic_int terminatedCode;

static void hostSend(uint16_t type, const void* payload, uint16_t length) {
    static uint32_t seq;
    unsigned char iv[16] = {0}, plain[32], out[64];
    int size = 4 + length;
    uint16_t head[4] = {1, 4 + 16 + size, 0, 0};
    iv[0] = (unsigned char)seq;
    memcpy(&head[2], &seq, 4);
    seq++;
    memcpy(plain, &type, 2);
    memcpy(plain + 2, &length, 2);
    memcpy(plain + 4, payload, length);
    memcpy(out, head, 8);
    CHECK(PltEncryptMessage(hostEncrypt, ALGORITHM_AES_GCM, 0, (unsigned char*)StreamConfig.remoteInputAesKey, 16,
                            iv, 16, out + 8, 16, plain, size, out + 24, &size));
    enet_peer_send(hostPeer, 0, enet_packet_create(out, 24 + size, ENET_PACKET_FLAG_RELIABLE));
}

static void hostReceive(ENetPacket* packet) {
    unsigned char iv[16] = {0}, plain[256];
    int size = (int)packet->dataLength - 24;
    CHECK(size >= 4 && size <= (int)sizeof(plain));
    iv[0] = packet->data[4];
    CHECK(PltDecryptMessage(hostDecrypt, ALGORITHM_AES_GCM, CIPHER_FLAG_NO_REPLAY_CHECK, 0, 0,
                            (unsigned char*)StreamConfig.remoteInputAesKey, 16, iv, 16, packet->data + 8, 16,
                            packet->data + 24, size, plain, &size));
    // 0x7A00: version 1, state, keepalive in seconds
    if (plain[0] == 0x00 && plain[1] == 0x7A) {
        CHECK(plain[2] == 8 && plain[4] == 1 && plain[6] == 30 && plain[7] == 0);
        pauseState = plain[5];
    }
}

static void hostThreadFunc(void* context) {
    ENetEvent event;
    while (!hostStop) {
        if (enet_host_service(host, &event, 5) > 0) {
            if (event.type == ENET_EVENT_TYPE_CONNECT) hostPeer = event.peer;
            if (event.type == ENET_EVENT_TYPE_RECEIVE) {
                hostReceive(event.packet);
                enet_packet_destroy(event.packet);
            }
        }
        if (hostPeer && atomic_exchange(&hostSendCurtain, false)) hostSend(0x7A01, (uint8_t[]){1, 2, 7, 0}, 4);
        if (hostPeer && atomic_exchange(&hostSendTermination, false)) {
            hostSend(0x0109, (uint8_t[]){0x80, 0x03, 0x00, 0x23}, 4);
        }
    }
}

static void streamTerminated(int code) { terminatedCode = code; }
#define WAIT_FOR(x) do { for (int ms = 0; !(x) && ms < 5000; ms++) PltSleepMs(1); CHECK(x); } while (0)

static void testControlStream(void) {
    PLT_THREAD thread;
    ENetAddress address;
    struct sockaddr_in* remote = (struct sockaddr_in*)&RemoteAddr;
    CHECK(initializePlatform() == 0);
    remote->sin_family = AF_INET;
    remote->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    AddrLen = sizeof(*remote);
    CHECK(enet_address_set_address(&address, (struct sockaddr*)remote, AddrLen) == 0);
    enet_address_set_port(&address, 0);
    host = enet_host_create(AF_INET, &address, 1, 0x30, 0, 0);
    CHECK(host);
    struct sockaddr_in bound;
    socklen_t boundLength = sizeof(bound);
    CHECK(getsockname(host->socket, (struct sockaddr*)&bound, &boundLength) == 0);
    ControlPortNumber = ntohs(bound.sin_port);
    memcpy(AppVersionQuad, (int[]){7, 1, 450, -1}, sizeof(AppVersionQuad));
    memcpy(StreamConfig.remoteInputAesKey, "0123456789abcdef", 16);
    AresStreamPauseVersion = 1;
    hostEncrypt = PltCreateCryptoContext(0);
    hostDecrypt = PltCreateCryptoContext(0);

    for (int round = 0; round < 3; round++) {
        bool hostEnds = round != 1;
        hostStop = false;
        hostPeer = NULL;
        pauseState = -1;
        terminatedCode = 12345;
        alreadyTerminated = ConnectionInterrupted = false;
        originalTerminationCallback = streamTerminated;
        ListenerCallbacks.connectionTerminated = ClInternalConnectionTerminated;
        CHECK(PltCreateThread("Host", hostThreadFunc, NULL, &thread) == 0);
        CHECK(initializeControlStream() == 0);
        CHECK(startControlStream() == 0);

        CHECK(LiGetHostStreamCurtain() == 0);
        hostSendCurtain = true;
        WAIT_FOR(LiGetHostStreamCurtain() == (LI_CURTAIN_SHOWN | (7 << 8)));
        CHECK(LiSetStreamPaused(true, 30) == 0);
        WAIT_FOR(pauseState == 1);
        CHECK(LiSetStreamPaused(false, 30) == 0);
        WAIT_FOR(pauseState == 0);

        if (hostEnds) {
            hostSendTermination = true;
            WAIT_FOR(terminatedCode == ML_ERROR_UNEXPECTED_EARLY_TERMINATION);
        }
        alreadyTerminated = true;
        LiInterruptConnection();
        CHECK(stopControlStream() == 0);
        destroyControlStream();
        CHECK(hostEnds || terminatedCode == 12345);
        hostStop = true;
        PltJoinThread(&thread);
        if (hostPeer) enet_peer_reset(hostPeer);
    }
    PltDestroyCryptoContext(hostEncrypt);
    PltDestroyCryptoContext(hostDecrypt);
    enet_host_destroy(host);
    cleanupPlatform();
}

int main(void) {
    memcpy(AppVersionQuad, (int[]){7, 1, 450, 0}, sizeof(AppVersionQuad));
    testTermination();
    testArguments();
    testRtsp();
    testAudio();
    testVideo();
    testPortOverrides();
    testControlStream();
    puts("PASS: termination, arguments, RTSP, audio, video, port overrides, control stream with 0x7A00 and 0x7A01");
    return 0;
}
