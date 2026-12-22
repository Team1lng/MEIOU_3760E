#include "../src/api/network/rtsp_receive_buffer.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <new>

// Optional host integration harness: RTSP_DUMMY_SINK_IMPLEMENTATION names a
// generated include containing the unchanged DummySink class, its methods,
// and live555_rtsp_stream_insert from testRTSPClient.cpp. Only live555 and the
// hardware endpoints below are stubbed; frame dispatch runs the production code.
#ifdef RTSP_DUMMY_SINK_IMPLEMENTATION
typedef bool Boolean;
const Boolean False = false;
const Boolean True = true;
typedef unsigned char u_int8_t;

struct UsageEnvironment
{
    template <class T> UsageEnvironment &operator<<(const T &) { return *this; }
    void setResultMsg(const char *) {}
};

struct TestSource
{
    unsigned requests = 0;
    unsigned requestedCapacity = 0;
    unsigned char *requestedBuffer = NULL;
    void getNextFrame(unsigned char *buffer, unsigned capacity,
                      void (*)(void *, unsigned, unsigned, timeval, unsigned),
                      void *, void (*)(void *), void *)
    {
        ++requests;
        requestedCapacity = capacity;
        requestedBuffer = buffer;
    }
};

struct TestRtpSource
{
    bool marker = true;
    bool curPacketMarkerBit() const { return marker; }
};

struct MediaSubsession
{
    bool audio;
    TestRtpSource source;
    explicit MediaSubsession(bool isAudio) : audio(isAudio) {}
    const char *mediumName() const { return audio ? "audio" : "video"; }
    const char *codecName() const { return audio ? "PCMU" : "H264"; }
    const char *fmtp_spropparametersets() const { return ""; }
    TestRtpSource *rtpSource() { return &source; }
};

struct MediaSink
{
    UsageEnvironment &environment;
    TestSource *fSource = NULL;
    explicit MediaSink(UsageEnvironment &env) : environment(env) {}
    virtual ~MediaSink() {}
    UsageEnvironment &envir() { return environment; }
    static void onSourceClosure(void *) {}
};

char *strDup(const char *input)
{
    if (input == NULL)
        return NULL;
    char *copy = new char[std::strlen(input) + 1];
    std::strcpy(copy, input);
    return copy;
}

struct SPropRecord
{
    unsigned char *sPropBytes;
    unsigned sPropLength;
};
SPropRecord *parseSPropParameterSets(const char *, unsigned &count)
{
    count = 0;
    return NULL;
}

struct record_data_node
{
    int len;
    bool is_video;
    unsigned char *data;
};

const int MODULE_ID_VDEC = 0;
const int TRANS_LIVE_VIDEO_START = 1;
const int E_STORAGE_ONGOING = 1;
const int E_IPC_ACTIVEATED = 1;
const int E_CHANNEL_VIDEO_MAIN = 0;
const int E_CHANNEL_AUDIO = 1;
const int E_VIDEO_I_FRAME = 0;
const int E_VIDEO_PB_FRAME = 1;
const int E_AUDIO_FRAME = 2;
static bool is_parse_sps_pps = true;
static unsigned decodedFrames = 0;
static unsigned recordedFrames = 0;
static unsigned tuyaVideoFrames = 0;
static unsigned tuyaAudioFrames = 0;
static bool failFrameAllocation = false;

void *ak_mem_alloc(int, std::size_t size)
{
    return failFrameAllocation ? NULL : std::malloc(size);
}
void ak_mem_free(void *data) { std::free(data); }
int tuya_event_state_get() { return 0; }
bool video_decode_push(char, unsigned char *, int) { ++decodedFrames; return true; }
bool video_record_data_push(record_data_node *) { ++recordedFrames; return true; }
bool is_sdcard_insert() { return false; }
int tuya_ipc_ss_get_status() { return 0; }
int tuya_ipc_register_status_get() { return E_IPC_ACTIVEATED; }
int h264_is_keyframe(const unsigned char *data, int) { return (*data & 0x1f) == 5; }
unsigned long long os_get_ms() { return 1; }
void tuya_ipc_ring_buffer_append_data(int channel, unsigned char *, int, int, unsigned long long)
{
    if (channel == E_CHANNEL_VIDEO_MAIN)
        ++tuyaVideoFrames;
    else
        ++tuyaAudioFrames;
}

#define private public
#include RTSP_DUMMY_SINK_IMPLEMENTATION
#undef private
#endif

namespace {

unsigned allocationCalls = 0;
bool failAllocation = false;

void *countedReallocate(void *data, std::size_t size)
{
    ++allocationCalls;
    return failAllocation ? NULL : std::realloc(data, size);
}

timeval at(long frame)
{
    timeval timestamp = {frame, 0};
    return timestamp;
}

RtspReceiveBuffer::FrameResult nal(RtspReceiveBuffer &buffer,
                                   unsigned char type, unsigned char payload,
                                   long frame, bool endOfPicture = true)
{
    buffer.data()[0] = type;
    buffer.data()[1] = payload;
    return buffer.receive(2, 0, at(frame), endOfPicture);
}

void testInitialCapacitiesAndStableBuffer()
{
    allocationCalls = 0;
    RtspReceiveBuffer video(false, true, countedReallocate);
    RtspReceiveBuffer audio(true, false, countedReallocate);
    assert(video.capacity() == 2U * 1024U * 1024U);
    assert(audio.capacity() == 64U * 1024U);
    assert(video.data() != NULL && audio.data() != NULL);
    unsigned char *const original = video.data();
    for (long frame = 0; frame < 100; ++frame)
    {
        assert(nal(video, 0x61, 0x80, frame) == RtspReceiveBuffer::Accept);
        assert(video.data() == original);
        assert(video.capacity() == 2U * 1024U * 1024U);
    }
    assert(allocationCalls == 2);
}

void testTruncationGrowthAndLegacyLimit()
{
    RtspReceiveBuffer buffer(false, true);
    const std::size_t oldCapacity = buffer.capacity();
    assert(buffer.receive(oldCapacity, 1, at(1), true) == RtspReceiveBuffer::DropTruncated);
    assert(buffer.capacity() > oldCapacity);
    assert(buffer.capacity() <= RtspReceiveBuffer::MaximumCapacity);
    assert(buffer.receive(buffer.capacity(),
                          RtspReceiveBuffer::MaximumCapacity - buffer.capacity(),
                          at(2), true) == RtspReceiveBuffer::DropTruncated);
    assert(buffer.capacity() == RtspReceiveBuffer::MaximumCapacity);
    assert(buffer.receive(buffer.capacity(), 1, at(3), true) == RtspReceiveBuffer::DropLimitExceeded);
    assert(buffer.capacity() == RtspReceiveBuffer::MaximumCapacity);
    assert(nal(buffer, 0x61, 0x80, 4) == RtspReceiveBuffer::DropUntilIdr);
    assert(nal(buffer, 0x65, 0x80, 5) == RtspReceiveBuffer::Accept);
    assert(nal(buffer, 0x61, 0x80, 6) == RtspReceiveBuffer::Accept);
}

void testOverflowAndInvalidSize()
{
    RtspReceiveBuffer buffer(false, true);
    const std::size_t original = buffer.capacity();
    assert(buffer.receive(1, std::numeric_limits<std::size_t>::max(), at(1), true)
           == RtspReceiveBuffer::DropLimitExceeded);
    assert(buffer.capacity() == original);
    assert(buffer.receive(std::numeric_limits<std::size_t>::max(), 1, at(2), true)
           == RtspReceiveBuffer::DropLimitExceeded);
    assert(buffer.capacity() == original);
    assert(buffer.receive(original + 1, 0, at(3), true) == RtspReceiveBuffer::DropInvalidSize);
    assert(nal(buffer, 0x61, 0x80, 4) == RtspReceiveBuffer::DropUntilIdr);
}

void testAllocationFailures()
{
    failAllocation = true;
    {
        RtspReceiveBuffer failed(false, true, countedReallocate);
        assert(failed.data() == NULL);
        assert(failed.capacity() == 0);
        assert(failed.receive(1, 0, at(1), true) == RtspReceiveBuffer::DropInvalidSize);
    }
    failAllocation = false;
    RtspReceiveBuffer buffer(false, true, countedReallocate);
    unsigned char *const original = buffer.data();
    const std::size_t oldCapacity = buffer.capacity();
    buffer.data()[0] = 0x65;
    failAllocation = true;
    assert(buffer.receive(oldCapacity, 1, at(2), true) == RtspReceiveBuffer::DropAllocationFailure);
    assert(buffer.data() == original);
    assert(buffer.capacity() == oldCapacity);
    assert(buffer.data()[0] == 0x65);
    failAllocation = false;
    assert(nal(buffer, 0x61, 0x80, 3) == RtspReceiveBuffer::DropUntilIdr);
    assert(nal(buffer, 0x65, 0x80, 4) == RtspReceiveBuffer::Accept);
}

void testEmptyFramesAndAudioRecovery()
{
    RtspReceiveBuffer audio(true, false);
    assert(audio.receive(0, 0, at(1), true) == RtspReceiveBuffer::DropEmpty);
    assert(audio.receive(audio.capacity(), 1, at(2), true) == RtspReceiveBuffer::DropTruncated);
    audio.data()[0] = 0;
    assert(audio.receive(1, 0, at(3), true) == RtspReceiveBuffer::Accept);

    RtspReceiveBuffer video(false, true);
    assert(video.receive(0, 0, at(1), true) == RtspReceiveBuffer::DropEmpty);
    assert(nal(video, 0x61, 0x80, 2) == RtspReceiveBuffer::Accept);
    assert(video.receive(0, 1, at(3), true) == RtspReceiveBuffer::DropTruncated);
    assert(nal(video, 0x61, 0x80, 4) == RtspReceiveBuffer::DropUntilIdr);
}

void testH264RecoveryNeedsNewCompleteIdr()
{
    RtspReceiveBuffer buffer(false, true);
    assert(buffer.receive(buffer.capacity(), 1, at(1), false) == RtspReceiveBuffer::DropTruncated);
    assert(nal(buffer, 0x67, 0x80, 1) == RtspReceiveBuffer::Accept);
    assert(nal(buffer, 0x68, 0x80, 1) == RtspReceiveBuffer::Accept);
    assert(nal(buffer, 0x61, 0x80, 2) == RtspReceiveBuffer::DropUntilIdr);
    assert(nal(buffer, 0x65, 0x80, 1) == RtspReceiveBuffer::DropUntilIdr);
    assert(nal(buffer, 0x65, 0x40, 3) == RtspReceiveBuffer::DropUntilIdr);
    buffer.data()[0] = 0x65;
    assert(buffer.receive(1, 0, at(4), true) == RtspReceiveBuffer::DropUntilIdr);
    assert(nal(buffer, 0x65, 0x80, 5, false) == RtspReceiveBuffer::Accept);
    assert(nal(buffer, 0x65, 0x40, 5, true) == RtspReceiveBuffer::Accept);
    assert(nal(buffer, 0x61, 0x80, 6) == RtspReceiveBuffer::Accept);
}

void testTruncatedIdrTailAndMissingEndMarker()
{
    RtspReceiveBuffer buffer(false, true);
    assert(buffer.receive(buffer.capacity(), 1, at(1), false) == RtspReceiveBuffer::DropTruncated);
    assert(nal(buffer, 0x65, 0x80, 2, false) == RtspReceiveBuffer::Accept);
    assert(buffer.receive(buffer.capacity(), 1, at(2), false) == RtspReceiveBuffer::DropTruncated);
    assert(nal(buffer, 0x65, 0x40, 2, true) == RtspReceiveBuffer::DropUntilIdr);
    assert(nal(buffer, 0x61, 0x80, 3) == RtspReceiveBuffer::DropUntilIdr);
    assert(nal(buffer, 0x65, 0x80, 4, false) == RtspReceiveBuffer::Accept);
    assert(nal(buffer, 0x61, 0x80, 5) == RtspReceiveBuffer::DropUntilIdr);
    assert(nal(buffer, 0x65, 0x40, 5) == RtspReceiveBuffer::DropUntilIdr);
    assert(nal(buffer, 0x65, 0x80, 6, true) == RtspReceiveBuffer::Accept);
    assert(nal(buffer, 0x61, 0x80, 7) == RtspReceiveBuffer::Accept);
}

void testIdrWithTrailingNonVcl()
{
    RtspReceiveBuffer buffer(false, true);
    assert(buffer.receive(buffer.capacity(), 1, at(1), false) == RtspReceiveBuffer::DropTruncated);
    assert(nal(buffer, 0x65, 0x80, 2, false) == RtspReceiveBuffer::Accept);
    assert(nal(buffer, 0x06, 0x80, 2, true) == RtspReceiveBuffer::Accept);
    assert(nal(buffer, 0x61, 0x80, 3) == RtspReceiveBuffer::Accept);
    assert(buffer.receive(buffer.capacity(), 1, at(4), false) == RtspReceiveBuffer::DropTruncated);
    assert(nal(buffer, 0x67, 0x80, 5) == RtspReceiveBuffer::Accept);
    assert(nal(buffer, 0x61, 0x80, 6) == RtspReceiveBuffer::DropUntilIdr);
    assert(nal(buffer, 0x65, 0x80, 7, false) == RtspReceiveBuffer::Accept);
    assert(nal(buffer, 0x68, 0x80, 7, true) == RtspReceiveBuffer::Accept);
    assert(nal(buffer, 0x61, 0x80, 8) == RtspReceiveBuffer::Accept);
}

#ifdef RTSP_DUMMY_SINK_IMPLEMENTATION
void expectDispatch(unsigned count)
{
    assert(decodedFrames == count);
    assert(recordedFrames == count);
    assert(tuyaVideoFrames == count);
    assert(tuyaAudioFrames == count);
}

void testDummySinkDispatch()
{
    UsageEnvironment env;
    MediaSubsession session(false);
    DummySink *sink = DummySink::createNew(env, session, "test");
    assert(sink != NULL);
    TestSource source;
    sink->fSource = &source;
    assert(sink->continuePlaying());

    // Deliver through the actual live555 callback and check every consumer.
    source.requestedBuffer[0] = 0x65;
    source.requestedBuffer[1] = 0x80;
    DummySink::afterGettingFrame(sink, 2, 1, at(1), 0);
    expectDispatch(0);
    assert(source.requestedCapacity == 2U * 1024U * 1024U);
    DummySink::afterGettingFrame(sink, 0, 0, at(2), 0);
    expectDispatch(0);
    source.requestedBuffer[0] = 0x61;
    DummySink::afterGettingFrame(sink, 2, 0, at(3), 0);
    expectDispatch(0);

    source.requestedBuffer[0] = 0x67;
    DummySink::afterGettingFrame(sink, 2, 0, at(4), 0);
    expectDispatch(1);
    source.requestedBuffer[0] = 0x65;
    source.requestedBuffer[1] = 0x80;
    session.source.marker = false;
    DummySink::afterGettingFrame(sink, 2, 0, at(5), 0);
    expectDispatch(2);
    source.requestedBuffer[1] = 0x40;
    session.source.marker = true;
    DummySink::afterGettingFrame(sink, 2, 0, at(5), 0);
    expectDispatch(3);
    source.requestedBuffer[0] = 0x61;
    DummySink::afterGettingFrame(sink, 2, 0, at(6), 0);
    expectDispatch(4);

    const unsigned before = source.requestedCapacity;
    DummySink::afterGettingFrame(sink, before, 1, at(7), 0);
    expectDispatch(4);
    assert(source.requestedCapacity > before);
    assert(source.requestedBuffer != NULL);
    assert(source.requests == 9);
    delete sink;

    MediaSubsession audioSession(true);
    sink = DummySink::createNew(env, audioSession, "audio");
    assert(sink != NULL);
    sink->fSource = &source;
    assert(sink->continuePlaying());
    assert(source.requestedCapacity == 64U * 1024U);
    delete sink;
}

void testForwardAllocationFailure()
{
    unsigned char frame[] = {0x65, 0x80};
    failFrameAllocation = true;
    const unsigned oldDecoded = decodedFrames;
    live555_rtsp_stream_insert(frame, sizeof(frame));
    assert(decodedFrames == oldDecoded);
    failFrameAllocation = false;
    live555_rtsp_stream_insert(NULL, 0);
    assert(decodedFrames == oldDecoded);
}
#endif

} // namespace

int main()
{
    testInitialCapacitiesAndStableBuffer();
    testTruncationGrowthAndLegacyLimit();
    testOverflowAndInvalidSize();
    testAllocationFailures();
    testEmptyFramesAndAudioRecovery();
    testH264RecoveryNeedsNewCompleteIdr();
    testTruncatedIdrTailAndMissingEndMarker();
    testIdrWithTrailingNonVcl();
    std::puts("RTSP receive buffer: 8 tests passed");
#ifdef RTSP_DUMMY_SINK_IMPLEMENTATION
    testDummySinkDispatch();
    testForwardAllocationFailure();
    std::puts("RTSP DummySink dispatch: 2 tests passed");
#endif
    return 0;
}
