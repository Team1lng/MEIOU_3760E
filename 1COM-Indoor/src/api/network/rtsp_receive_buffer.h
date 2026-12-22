#ifndef RTSP_RECEIVE_BUFFER_H
#define RTSP_RECEIVE_BUFFER_H

#include <cstddef>
#include <cstdlib>
#include <sys/time.h>

// live555 supplies one complete NAL (or its truncated prefix) per callback.
// Buffer growth only happens after a truncation; that callback is always dropped.
class RtspReceiveBuffer
{
public:
    static const std::size_t VideoCapacity = 2U * 1024U * 1024U;
    static const std::size_t AudioCapacity = 64U * 1024U;
    static const std::size_t MaximumCapacity = 5U * 1024U * 1024U;

    enum FrameResult
    {
        Accept,
        DropEmpty,
        DropTruncated,
        DropLimitExceeded,
        DropAllocationFailure,
        DropInvalidSize,
        DropUntilIdr
    };

    // The allocator must return malloc-compatible storage. Injection permits
    // exercising memory pressure without depending on host overcommit settings.
    typedef void *(*Reallocate)(void *, std::size_t);

    RtspReceiveBuffer(bool audio, bool h264, Reallocate reallocate = std::realloc)
        : data_(NULL), capacity_(0), reallocate_(reallocate), h264_(h264),
          waitingForIdr_(false), receivingIdr_(false), damagedTime_(), idrTime_()
    {
        const std::size_t initialCapacity = audio ? AudioCapacity : VideoCapacity;
        data_ = static_cast<unsigned char *>(reallocate_(NULL, initialCapacity));
        if (data_ != NULL)
            capacity_ = initialCapacity;
    }

    ~RtspReceiveBuffer()
    {
        std::free(data_);
    }

    unsigned char *data() { return data_; }
    std::size_t capacity() const { return capacity_; }

    FrameResult receive(std::size_t frameSize, std::size_t truncatedBytes,
                        const timeval &presentationTime, bool endOfPicture)
    {
        if (truncatedBytes != 0)
        {
            lostPicture(presentationTime);
            // Check before adding: this also rejects an overflowing size sum.
            if (frameSize > MaximumCapacity || truncatedBytes > MaximumCapacity - frameSize)
                return DropLimitExceeded;

            const std::size_t required = frameSize + truncatedBytes;
            if (required > capacity_)
            {
                std::size_t nextCapacity = capacity_ * 2;
                if (nextCapacity > MaximumCapacity)
                    nextCapacity = MaximumCapacity;
                if (nextCapacity < required)
                    nextCapacity = required;
                void *const replacement = reallocate_(data_, nextCapacity);
                if (replacement == NULL)
                    return DropAllocationFailure;
                data_ = static_cast<unsigned char *>(replacement);
                capacity_ = nextCapacity;
            }
            return DropTruncated;
        }

        if (frameSize == 0)
            return DropEmpty;
        if (data_ == NULL || frameSize > capacity_)
        {
            lostPicture(presentationTime);
            return DropInvalidSize;
        }
        if (!h264_ || !waitingForIdr_)
            return Accept;

        const unsigned char nalType = data_[0] & 0x1f;
        if (nalType >= 6 && nalType <= 12)
        {
            // Keep complete SPS/PPS and other non-VCL NALs flowing. The final
            // marker can be on trailing SEI/filler rather than the last slice.
            if (receivingIdr_ && sameTime(presentationTime, idrTime_) && endOfPicture)
            {
                waitingForIdr_ = false;
                receivingIdr_ = false;
            }
            return Accept;
        }

        if (nalType != 5 || frameSize < 2 || sameTime(presentationTime, damagedTime_))
            return DropUntilIdr;

        if (!receivingIdr_ || !sameTime(presentationTime, idrTime_))
        {
            // first_mb_in_slice is the first Exp-Golomb value after the NAL
            // header. Its value is zero exactly when this first bit is one.
            // Starting at a later slice would forward an incomplete IDR picture.
            if ((data_[1] & 0x80) == 0)
                return DropUntilIdr;
            receivingIdr_ = true;
            idrTime_ = presentationTime;
        }

        // IDR slices can flow immediately, but dependent pictures stay blocked
        // until the RTP marker confirms the end of that IDR. A truncated later
        // slice calls lostPicture() and rejects the rest of the damaged picture.
        if (endOfPicture)
        {
            waitingForIdr_ = false;
            receivingIdr_ = false;
        }
        return Accept;
    }

private:
    RtspReceiveBuffer(const RtspReceiveBuffer &) = delete;
    RtspReceiveBuffer &operator=(const RtspReceiveBuffer &) = delete;

    static bool sameTime(const timeval &left, const timeval &right)
    {
        return left.tv_sec == right.tv_sec && left.tv_usec == right.tv_usec;
    }

    void lostPicture(const timeval &presentationTime)
    {
        if (h264_)
        {
            waitingForIdr_ = true;
            receivingIdr_ = false;
            damagedTime_ = presentationTime;
        }
    }

    unsigned char *data_;
    std::size_t capacity_;
    Reallocate reallocate_;
    bool h264_;
    bool waitingForIdr_;
    bool receivingIdr_;
    timeval damagedTime_;
    timeval idrTime_;
};

#endif
