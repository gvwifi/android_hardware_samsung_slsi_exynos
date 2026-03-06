/*
 * Copyright Samsung Electronics Co.,LTD.
 * Copyright (C) 2015 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <sys/mman.h>
#include <sys/types.h>

#include <linux/videodev2.h>
#include <linux/ion.h>

#include <ion/ion.h>
#include <system/graphics.h>

#include <ExynosJpegEncoderForCamera.h>

#include "hwjpeg-internal.h"
#include "AppMarkerWriter.h"
#include "hwjpeg-libcsc.h"
#include "IFDWriter.h"

// Data length written by H/W without the scan data.
#define NECESSARY_JPEG_LENGTH   (0x24B + 2 * JPEG_MARKER_SIZE)

static size_t GetImageLength(unsigned int width, unsigned int height, int v4l2Format)
{
    size_t size = width * height;

    switch(v4l2Format) {
        case V4L2_PIX_FMT_YUYV:
        case V4L2_PIX_FMT_YVYU:
        case V4L2_PIX_FMT_UYVY:
        case V4L2_PIX_FMT_VYUY:
        case V4L2_PIX_FMT_NV16:
        case V4L2_PIX_FMT_NV61:
        case V4L2_PIX_FMT_YUV422P:
            return size * 2;
        case V4L2_PIX_FMT_NV12:
        case V4L2_PIX_FMT_NV21:
        case V4L2_PIX_FMT_YUV420:
            return size + (size / 4) * 2;
    }

    return 0;
}

ExynosJpegEncoderForCamera::ExynosJpegEncoderForCamera(bool bBTBComp)
        : m_phwjpeg4thumb(NULL), m_fdIONClient(-1), m_fdIONThumbImgBuffer(-1), m_pIONThumbImgBuffer(NULL),
          m_szIONThumbImgBuffer(0), m_pIONThumbJpegBuffer(NULL), m_szIONThumbJpegBuffer(0),
          m_nThumbWidth(0), m_nThumbHeight(0), m_nThumbQuality(0),
          m_iHWScalerID(CSC_HW_SC1), m_pStreamBase(NULL), m_fThumbBufferType(0)
{
    m_pAppWriter = new CAppMarkerWriter();
    if (!m_pAppWriter) {
        ALOGE("Failed to allocated an instance of CAppMarkerWriter");
        return;
    }

    m_phwjpeg4thumb = new CHWJpegV4L2Compressor();
    if (!m_phwjpeg4thumb) {
        ALOGE("Failed to create thumbnail compressor!");
        return;
    }

    if (!m_phwjpeg4thumb->SetChromaSampFactor(2, 2)) {
        ALOGE("Failed to configure chroma subsampling factor to YUV420 for thumbnail compression");
    }

    m_pLibCSC = new CLibCSC;
    if (m_pLibCSC) {
        if (!m_pLibCSC->init(m_iHWScalerID - CSC_HW_SC0)) {
            ALOGE("Failed to create LibCSC instance of HW%d", m_iHWScalerID);
            delete m_pLibCSC;
            m_pLibCSC = NULL;
        }
    } else {
        ALOGE("Failed to create CLibCSC");
    }

    m_fdIONClient = ion_open();
    if (m_fdIONClient < 0) {
        ALOGERR("Failed to create ION client for thumbnail conversion");
    }

    if (!bBTBComp)
        SetState(STATE_NO_BTBCOMP);

    // STATE_THUMBSIZE_CHANGED is to know if thumbnail image size need to be
    // configured to HWJPEG. If HWJPEG does not support for back-to-back
    // compression, it should not be configured.
    if (IsBTBCompressionSupported())
        SetState(STATE_THUMBSIZE_CHANGED);

    // Do not cache clean even the cacheable buffers because
    // it is guaranteed that the source buffer is not written by CPU
    GetCompressor().SetAuxFlags(EXYNOS_HWJPEG_AUXOPT_SRC_NOCACHECLEAN);

    ALOGD("ExynosJpegEncoderForCamera Created: %p, ION %d", this, m_fdIONClient);
}

ExynosJpegEncoderForCamera::~ExynosJpegEncoderForCamera()
{
    delete m_pAppWriter;
    delete m_pLibCSC;
    delete m_phwjpeg4thumb;

    if (m_pIONThumbImgBuffer != NULL)
        munmap(m_pIONThumbImgBuffer, m_szIONThumbImgBuffer);

    if (m_fdIONThumbImgBuffer >= 0)
        close(m_fdIONThumbImgBuffer);

    if (m_pIONThumbJpegBuffer)
        munmap(m_pIONThumbJpegBuffer, m_szIONThumbJpegBuffer);

    if (m_fdIONClient >= 0)
        ion_close(m_fdIONClient);

    ALOGD("ExynosJpegEncoderForCamera Destroyed: %p, ION %d, ThumIMG %d ThumbJPG %p",
            this, m_fdIONClient, m_fdIONThumbImgBuffer, m_pIONThumbJpegBuffer);
}

int ExynosJpegEncoderForCamera::setThumbnailSize(int w, int h)
{
    if ((m_nThumbWidth == w) && (m_nThumbHeight == h))
        return 0;

    // w == 0 and h == 0 resets thumbnail configuration
    if (((w | h) != 0) && ((w < 16) || (h < 16))) {
        ALOGE("Too small thumbnail image size %dx%d", w, h);
        return -1;
    }

    m_nThumbWidth = w;
    m_nThumbHeight = h;

    if (IsBTBCompressionSupported())
        SetState(STATE_THUMBSIZE_CHANGED);

    return 0;
}

int ExynosJpegEncoderForCamera::setThumbnailQuality(int quality)
{
    if (m_nThumbQuality == quality)
        return 0;

    if ((quality > 100) || (quality < 1)) {
        ALOGE("Invalid quality factor %d for thumbnail image", quality);
        return -1;
    }

    m_nThumbQuality = quality;

    return GetCompressor().SetQuality(0, m_nThumbQuality) ? 0 : -1;
}

bool ExynosJpegEncoderForCamera::EnsureFormatIsApplied() {
    if (TestStateEither(STATE_PIXFMT_CHANGED | STATE_SIZE_CHANGED | STATE_THUMBSIZE_CHANGED)) {
        int thumb_width = m_nThumbWidth;
        int thumb_height = m_nThumbHeight;
        int width = 0;
        int height = 0;

        if (IsThumbGenerationNeeded() || !IsBTBCompressionSupported()) {
            thumb_width = 0;
            thumb_height = 0;
        }

        getSize(&width, &height);
        if (!GetCompressor().SetImageFormat(
                    getColorFormat(), width, height, thumb_width, thumb_height))
            return false;

        ClearState(STATE_PIXFMT_CHANGED | STATE_SIZE_CHANGED | STATE_THUMBSIZE_CHANGED);
    }

    return true;
}

size_t ExynosJpegEncoderForCamera::RemoveTrailingDummies(char *base, size_t len)
{
    ALOG_ASSERT(len > 4);
    ALOG_ASSERT((base[0] == 0xFF) && (base[1] == 0xD8)); // SOI marker

    size_t riter = len - 2;

    while (riter > 0) {
        if ((base[riter] == 0xFF) && (base[riter + 1] == 0xD9)) { // EOI marker
            ALOGI_IF(riter < (len - 2), "Found %zu dummies after EOI", len - riter - 2);
            return riter + 2;
        }
        riter--;
    }

    ALOGE("EOI is not found!");
    ALOG_ASSERT(true);

    return 0;
}

void *ExynosJpegEncoderForCamera::tCompressThumbnail(void *p)
{
    ExynosJpegEncoderForCamera *encoder = reinterpret_cast<ExynosJpegEncoderForCamera *>(p);

    size_t thumblen = encoder->CompressThumbnail();
    return reinterpret_cast<void *>(thumblen);
}

bool ExynosJpegEncoderForCamera::ProcessExif(char *base, size_t limit,
                                             exif_attribute_t *exifInfo,
                                             debug_attribute_t *debuginfo)
{
    // PREREQUISITES: The main and the thumbnail image size should be configured before.

    // Sanity chck
    uint32_t width = 0;
    uint32_t height = 0;

    getSize(reinterpret_cast<int *>(&width), reinterpret_cast<int *>(&height));

    if (exifInfo) {
        if ((exifInfo->width != width) || (exifInfo->height != height)) {
            ALOGE("Inconsistant image dimension: Exif %dx%d, Thumb %dx%d",
                    exifInfo->width, exifInfo->height, width, height);
            return false;
        }

        if (exifInfo->enableThumb) {
            if ((exifInfo->widthThumb != static_cast<uint32_t>(m_nThumbWidth)) ||
                    (exifInfo->heightThumb != static_cast<uint32_t>(m_nThumbHeight))) {
                ALOGE("Inconsistant thumbnail information: Exif %dx%d, Thumb %dx%d",
                        exifInfo->widthThumb, exifInfo->heightThumb, m_nThumbWidth, m_nThumbHeight);
                return false;
            }
        }
    }

    // Giving appwriter the address beyond SOS marker
    // because it is handled by this class
    size_t align = 16;
    if (!!(GetDeviceCapabilities() & V4L2_CAP_EXYNOS_JPEG_NO_STREAMBASE_ALIGN))
        align = 1;

    m_pAppWriter->PrepareAppWriter(base + JPEG_MARKER_SIZE, exifInfo, debuginfo);

    if (limit <= (m_pAppWriter->CalculateAPPSize(0) + NECESSARY_JPEG_LENGTH)) {
        ALOGE("Too small JPEG stream buffer size, %zu bytes", limit);
        return false;
    }

    bool reserve_thumbspace = true;

    // If the length of the given stream buffer is too small, and thumbnail
    // compression is also required, the compressed stream data of the main
    // image is appeneded after the end of the fields if IFD1. The place is
    // actually reserved for the embedded thumbnail but the main JPEG stream
    // is written in this case because it is unknown how the compressed data
    // of the thumbnail image will be.
    // After the main and the thumbnail image compressions are completed,
    // the compressed data of the main image is shifted by the length of the
    // compressed data of the thumbnail image. Then the compressed data of
    // the thumbnail image is copied to the place for it.
    if (!exifInfo || !exifInfo->enableThumb || (limit < (JPEG_MAX_SEGMENT_SIZE * 10)))
        reserve_thumbspace = false;

    m_pAppWriter->Write(reserve_thumbspace, JPEG_MARKER_SIZE, align,
                        TestState(STATE_HWFC_ENABLED));

    ALOGD("Image compression starts from offset %zu (APPx size %zu, HWFC? %d, NBTB? %d)",
          PTR_DIFF(base, m_pAppWriter->GetMainStreamBase()), m_pAppWriter->CalculateAPPSize(),
	TestState(STATE_HWFC_ENABLED),TestState(STATE_NO_BTBCOMP));

    return true;
}

bool ExynosJpegEncoderForCamera::PrepareCompression(bool thumbnail)
{
    if (!thumbnail)
        return true;

    if (IsThumbGenerationNeeded()) {
        if (pthread_create(&m_threadWorker, NULL,
                tCompressThumbnail, reinterpret_cast<void *>(this)) != 0) {
            ALOGERR("Failed to create thumbnail generation thread");
            return false;
        }
    } else {
        // allocate temporary thumbnail stream buffer
        // to prevent overflow of the compressed stream
        if (!AllocThumbJpegBuffer()) {
            return false;
        }
    }

    if (!TestState(STATE_NO_BTBCOMP) && IsBTBCompressionSupported()) {
        if (!GetCompressor().SetJpegBuffer2(m_pIONThumbJpegBuffer, m_szIONThumbJpegBuffer)) {
            ALOGE("Failed to configure thumbnail buffer @ %p(size %zu)",
                  m_pIONThumbJpegBuffer, m_szIONThumbJpegBuffer);
            return false;
        }
    }

    return true;
}

int ExynosJpegEncoderForCamera::encode(int *size, exif_attribute_t *exifInfo,
                                       char** pcJpegBuffer, debug_attribute_t *debugInfo)
{
    if (!(*pcJpegBuffer)) {
        ALOGE("Target stream buffer is not specified");
        return -1;
    }

    if (*size <= 0) {
        ALOGE("Too small stram buffer length %d bytes", *size);
        return -1;
    }

    m_pStreamBase = *pcJpegBuffer;
    m_nStreamSize = *size; // contains max buffer length until the compression finishes

    char *jpeg_base = m_pStreamBase;

    ALOGI_IF(!exifInfo, "Exif is not specified. Skipping writing APP1 marker");
    ALOGI_IF(!debugInfo,
            "Debugging information is not specified. Skipping writing APP4 marker");
    ALOGD("Given stream buffer size: %d bytes", *size);

    CStopWatch stopwatch(true);

    if (!ProcessExif(jpeg_base, m_nStreamSize, exifInfo, debugInfo))
        return -1;

    /* DIAGNOSTIC: Dump the APP11 region right after ProcessExif to verify
     * WriteAPP11 wrote the correct bytes.  We dump 8 bytes starting 4 bytes
     * before mainbase (the expected location of the APP11 marker). */
    {
        char *mb = m_pAppWriter->GetMainStreamBase();
        size_t app11sz = m_pAppWriter->GetApp11Size();
        if (app11sz > 0 && mb >= m_pStreamBase + app11sz) {
            char *app11 = mb + JPEG_MARKER_SIZE - (ssize_t)app11sz;
            ALOGD("POST-EXIF APP11 region (off=%zd, app11sz=%zu): "
                  "%02X %02X %02X %02X  %02X %02X %02X %02X",
                  PTR_DIFF(m_pStreamBase, app11), app11sz,
                  (uint8_t)app11[0], (uint8_t)app11[1],
                  (uint8_t)app11[2], (uint8_t)app11[3],
                  (uint8_t)app11[4], (uint8_t)app11[5],
                  (uint8_t)app11[6], (uint8_t)app11[7]);
        } 
    }

    int buffsize = static_cast<int>(m_nStreamSize - PTR_DIFF(m_pStreamBase, m_pAppWriter->GetMainStreamBase()));
    if (setOutBuf(m_pAppWriter->GetMainStreamBase(),buffsize) < 0) {
        ALOGE("Failed to configure stream buffer : addr %p, streamSize %d",
              m_pAppWriter->GetMainStreamBase(), buffsize);
        return -1;
    }

    bool block_mode = !TestState(STATE_HWFC_ENABLED);
    bool thumbenc = m_pAppWriter->GetThumbStreamBase() != NULL;
    size_t thumblen = 0;

    //        THUMB REQ? | THUMB IMG GIVEN? | B2B COMP? | HWFC(NONBLOCKING)?
    // CASE1:      O     |        X         |     -     |         X
    // CASE2:      O     |        X         |     -     |         O
    // CASE3:      O     |        O         |     X     |         X
    // CASE4:      O     |        O         |     O     |         X
    // CASE5:      O     |        O         |     O     |         O
    // CASE6:      X     |        -         |     -     |         -
    // CASE7:      O     |        O         |     X     |         O
    //
    // CASE1 = thumbenc && IsThumbGenerationNeeded() && block_mode
    // CASE2 = thumbenc && IsThumbGenerationNeeded() && !block_mode
    // CASE3 = thumbenc && !IsThumbGenerationNeeded() && !IsBTBCompressionSupported() && !block_mode
    // CASE4 = thumbenc && !IsThumbGenerationNeeded() && !STATE_NO_BTBCOMP && IsBTBCompressionSupported() && !block_mode
    // CASE5 = thumbenc && !IsThumbGenerationNeeded() && !STATE_NO_BTBCOMP && IsBTBCompressionSupported() && block_mode
    // CASE6 = !thumbenc
    // CASE7 = thumbenc && !IsThumbGenerationNeeded() && STATE_NO_BTBCOMP && block_mode

    if (!thumbenc) {
        // Confirm that no thumbnail information is transferred to HWJPEG
        setThumbnailSize(0, 0);
    } else if (!IsThumbGenerationNeeded() && IsBTBCompressionSupported() &&
               (m_fThumbBufferType != checkInBufType())) {
        ALOGE("Buffer types of thumbnail(%d) and main(%d) images should be the same",
                m_fThumbBufferType, checkInBufType());
        return -1;
    } else if (!IsThumbGenerationNeeded() && (m_fThumbBufferType == 0)) {
        // Thumbnail buffer configuration failed but the client forces to compress with thumbnail
        ThumbGenerationNeeded();
        SetState(STATE_THUMBSIZE_CHANGED);
    }

    if (!EnsureFormatIsApplied()) {
        ALOGE("Failed to confirm format");
        return -1;
    }

    if (!PrepareCompression(thumbenc)) {
        ALOGE("Failed to prepare compression");
        return -1;
    }

    ssize_t mainlen = GetCompressor().Compress(&thumblen, block_mode);
    if (mainlen < 0) {
        ALOGE("Error occured while JPEG compression: %zd", mainlen);
        return -1;
    }

    if (mainlen == 0) { /* non-blocking compression */
        ALOGD("Waiting for MCSC run");
        return 0;
    }

    *size = static_cast<int>(FinishCompression(mainlen, thumblen));
    if (*size < 0)
        return -1;

    ALOGD("....compression delay(usec.): HW %u, Total %lu)",
          GetHWDelay(), stopwatch.GetElapsed());

    return 0;
}

ssize_t ExynosJpegEncoderForCamera::FinishCompression(size_t mainlen, size_t thumblen)
{
    bool btb = false;
    size_t max_streamsize = m_nStreamSize;
    char *mainbase = m_pAppWriter->GetMainStreamBase();
    char *thumbbase = m_pAppWriter->GetThumbStreamBase();
    /*
     * Track how far the main JPEG payload was shifted by the !IsThumbSpaceReserved()
     * memmove.  When that memmove fires, the content at mainbase[] moves to
     * mainbase + thumblen, so our post-processing must use (mainbase + main_shift).
     */
    size_t main_shift = 0;

    m_nStreamSize = 0;

    mainlen = RemoveTrailingDummies(mainbase, mainlen);

    // Clearing SOI of the main image written by H/W
    m_pAppWriter->GetMainStreamBase()[0] = 0;
    m_pAppWriter->GetMainStreamBase()[1] = 0;

    if (thumbbase) {
        if (IsThumbGenerationNeeded()) {
            void *len;
            int ret = pthread_join(m_threadWorker, &len);
            if (ret != 0) {
                ALOGERR("Failed to wait thumbnail thread(%d)", ret);
                return -1;
            }

            if (len == NULL)
                ALOGE("Error occurred during thumbnail creation: no thumbnail is embedded");

            thumblen = reinterpret_cast<size_t>(len);
        } else if (TestState(STATE_NO_BTBCOMP) || !IsBTBCompressionSupported()) {
            thumblen = CompressThumbnailOnly(m_pAppWriter->GetMaxThumbnailSize(), m_nThumbQuality, getColorFormat(), checkInBufType());
        } else {
            btb = true;
        }

        size_t max_thumb = min(m_pAppWriter->GetMaxThumbnailSize(), max_streamsize - m_pAppWriter->CalculateAPPSize(0) - mainlen);

        if (thumblen > max_thumb) {
            ALOGI("Too large thumbnail (%dx%d) stream size %zu (max: %zu, quality factor %d)",
                  m_nThumbWidth, m_nThumbHeight, thumblen, max_thumb, m_nThumbQuality);
            ALOGI("Retrying thumbnail compression with quality factor 50");
            thumblen = CompressThumbnailOnly(max_thumb, 50, getColorFormat(), checkInBufType());
            if (thumblen == 0)
                return -1;
        }

        if (!m_pAppWriter->IsThumbSpaceReserved()) {
            if (PTR_TO_ULONG(m_pStreamBase + max_streamsize) <
                        PTR_TO_ULONG(mainbase + mainlen + thumblen - JPEG_MARKER_SIZE)) {
                ALOGE("Too small JPEG buffer length %zu (APP %zu, Main %zu, Thumb %zu)",
                      max_streamsize, m_pAppWriter->CalculateAPPSize(thumblen), mainlen, thumblen);
                return -1;
            }

            // the SOI of the stream of the main image is stored after the APP4 or APP11 segment if they exist.
            memmove(m_pAppWriter->GetApp1End() + thumblen, m_pAppWriter->GetApp1End(),
                    mainlen + PTR_DIFF(m_pAppWriter->GetApp1End(), m_pAppWriter->GetMainStreamBase()));
            m_pAppWriter->UpdateApp1Size(thumblen);

            // Record the shift so post-processing patches the correct location.
            main_shift = thumblen;

            // m_nAppLength has the value of appwriter.GetExactAPPSize()
            // Therefore m_nStreamSize should be initialized with thumbnail stream length;
        }

        if (thumblen > 0) {
            memcpy(m_pAppWriter->GetThumbStreamBase(), m_pIONThumbJpegBuffer, thumblen);
            m_pAppWriter->Finalize(thumblen);
        }

        if (m_pAppWriter->IsThumbSpaceReserved()) {
            // clear the possible stale data in the dummy area after the thumbnail stream
            memset(m_pAppWriter->GetThumbStreamBase() + thumblen, 0,
                   m_pAppWriter->GetMaxThumbnailSize() - thumblen);
        }
    } else {
        thumblen = 0;
    }

    /*
     * JPEG stream post-processing: must run AFTER the thumbnail memmove so
     * that the patches land at the final location visible to ExifInterface.
     *
     * JPEG buffer layout after all APP/thumb writes:
     *   [SOI][APP1][thumb(or gap)][APP11 header][mainbase[0..1]][mainbase[2..]= HW JPEG]
     *
     * If !IsThumbSpaceReserved() the memmove above shifted everything from
     * App1End forward by thumblen bytes.  m_pMainBase is a cached pointer that
     * was NOT updated, so the actual start of the HW-JPEG payload is at
     *   mainbase + thumblen_shifted
     * where thumblen_shifted = thumblen if the memmove ran, else 0.
     *
     * We use the fact that when the memmove DID run, thumblen > 0 and
     * !IsThumbSpaceReserved() was true at execution time (we track it with
     * the local 'main_shift' variable set inside the thumbbase block).
     */
    {
        char *patch_base = mainbase + main_shift;

        /*
         * Step 1: Remove HW alignment bytes at patch_base[2].
         *
         * mainbase[0..1] are inside APP11's declared length field and are
         * invisible to ExifInterface.  ExifInterface starts reading at [2].
         * The HW emits 0x01 alignment fill bytes before the first real
         * 0xFF marker.  Compact them out.
         */
        {
            size_t hw_start = 2;
            while (hw_start < mainlen && (uint8_t)patch_base[hw_start] != 0xFF)
                hw_start++;

            if (hw_start > 2) {
                size_t skip = hw_start - 2;
                ALOGD("Removing %zu HW JPEG alignment bytes (fill=0x%02X) at mainbase+2",
                      skip, (uint8_t)patch_base[2]);
                memmove(patch_base + 2, patch_base + hw_start, mainlen - hw_start);
                mainlen -= skip;
            }
        }

        /*
         * Step 2: Insert DQT tables at patch_base[2] if missing.
         *
         * The Samsung JPEG HX hardware omits DQT markers.  libjpeg and
         * ExifInterface need them before SOF0.  We insert luma + chroma
         * tables computed from the same scale formula as the kernel driver.
         */
        {
            static const uint8_t s_luma_base[64] = {
                16, 11, 10, 16, 24, 40, 51, 61,
                12, 12, 14, 19, 26, 58, 60, 55,
                14, 13, 16, 24, 40, 57, 69, 56,
                14, 17, 22, 29, 51, 87, 80, 62,
                18, 22, 37, 56, 68,109,103, 77,
                24, 35, 55, 64, 81,104,113, 92,
                49, 64, 78, 87,103,121,120,101,
                72, 92, 95, 98,112,100,103, 99
            };
            static const uint8_t s_chroma_base[64] = {
                17, 18, 24, 47, 99, 99, 99, 99,
                18, 21, 26, 66, 99, 99, 99, 99,
                24, 26, 56, 99, 99, 99, 99, 99,
                47, 66, 99, 99, 99, 99, 99, 99,
                99, 99, 99, 99, 99, 99, 99, 99,
                99, 99, 99, 99, 99, 99, 99, 99,
                99, 99, 99, 99, 99, 99, 99, 99,
                99, 99, 99, 99, 99, 99, 99, 99
            };
            static const uint8_t s_zigzag[64] = {
                 0,  1,  8, 16,  9,  2,  3, 10,
                17, 24, 32, 25, 18, 11,  4,  5,
                12, 19, 26, 33, 40, 48, 41, 34,
                27, 20, 13,  6,  7, 14, 21, 28,
                35, 42, 49, 56, 57, 50, 43, 36,
                29, 22, 15, 23, 30, 37, 44, 51,
                58, 59, 52, 45, 38, 31, 39, 46,
                53, 60, 61, 54, 47, 55, 62, 63
            };

            bool has_dqt = false;
            {
                size_t pos = 2;
                while (pos + 3 < mainlen) {
                    if ((uint8_t)patch_base[pos] != 0xFF) { pos++; continue; }
                    uint8_t m = (uint8_t)patch_base[pos + 1];
                    if (m == 0xDB) { has_dqt = true; break; }
                    if (m == 0xC0 || m == 0xC2) { break; }
                    if (pos + 3 < mainlen) {
                        uint16_t seglen = ((uint8_t)patch_base[pos + 2] << 8) |
                                          (uint8_t)patch_base[pos + 3];
                        if (seglen < 2) break;
                        pos += 2 + seglen;
                    } else break;
                }
            }

            if (!has_dqt) {
                const size_t DQT_ONE  = 69;
                const size_t DQT_BOTH = DQT_ONE * 2;
                /* Safety: ensure DQT insertion won't overflow the stream buffer */
                if (PTR_TO_ULONG(patch_base + mainlen + DQT_BOTH) >
                        PTR_TO_ULONG(m_pStreamBase + max_streamsize)) {
                    ALOGE("No room for DQT insertion (mainlen=%zu, shift=%zu, bufsize=%zu); skipping",
                          mainlen, main_shift, max_streamsize);
                } else {
                int qf = m_nQFactor;
                if (qf <= 0) qf = 96;
                unsigned int scale = (qf < 50) ? (5000u / (unsigned)qf)
                                               : (200u - (unsigned)(qf * 2));
                auto getq = [](uint8_t base, unsigned int s) -> uint8_t {
                    uint32_t v = ((uint32_t)base * s + 50) / 100;
                    v &= 0xFF;
                    if (v < 1)   v = 1;
                    if (v > 255) v = 255;
                    return (uint8_t)v;
                };
                uint8_t luma_dqt[64], chroma_dqt[64];
                for (int i = 0; i < 64; i++) {
                    luma_dqt[i]   = getq(s_luma_base[s_zigzag[i]],   scale);
                    chroma_dqt[i] = getq(s_chroma_base[s_zigzag[i]], scale);
                }
                memmove(patch_base + 2 + DQT_BOTH, patch_base + 2, mainlen - 2);
                mainlen += DQT_BOTH;
                char *p = patch_base + 2;
                p[0] = (char)0xFF;  p[1] = (char)0xDB;
                p[2] = 0x00;        p[3] = 0x43;
                p[4] = 0x00;
                for (int i = 0; i < 64; i++) p[5 + i] = (char)luma_dqt[i];
                p += DQT_ONE;
                p[0] = (char)0xFF;  p[1] = (char)0xDB;
                p[2] = 0x00;        p[3] = 0x43;
                p[4] = 0x01;
                for (int i = 0; i < 64; i++) p[5 + i] = (char)chroma_dqt[i];
                ALOGD("Inserted DQT tables (quality=%d, scale=%u, shift=%zu) into main JPEG",
                      qf, scale, main_shift);
                } /* DQT room check */
            }
        }

        /* Step 3: Diagnostic dump — log what ExifInterface will see at patch_base[2] */
        {
            const size_t DUMP_LEN = 32;
            size_t avail = (mainlen > 2 + DUMP_LEN) ? DUMP_LEN : (mainlen > 2 ? mainlen - 2 : 0);
            if (avail >= 2) {
                ALOGD("JPEG at mainbase[2]+shift=%zu: "
                      "%02X %02X %02X %02X %02X %02X %02X %02X "
                      "%02X %02X %02X %02X %02X %02X %02X %02X",
                      main_shift,
                      avail >  0 ? (uint8_t)patch_base[2]  : 0,
                      avail >  1 ? (uint8_t)patch_base[3]  : 0,
                      avail >  2 ? (uint8_t)patch_base[4]  : 0,
                      avail >  3 ? (uint8_t)patch_base[5]  : 0,
                      avail >  4 ? (uint8_t)patch_base[6]  : 0,
                      avail >  5 ? (uint8_t)patch_base[7]  : 0,
                      avail >  6 ? (uint8_t)patch_base[8]  : 0,
                      avail >  7 ? (uint8_t)patch_base[9]  : 0,
                      avail >  8 ? (uint8_t)patch_base[10] : 0,
                      avail >  9 ? (uint8_t)patch_base[11] : 0,
                      avail > 10 ? (uint8_t)patch_base[12] : 0,
                      avail > 11 ? (uint8_t)patch_base[13] : 0,
                      avail > 12 ? (uint8_t)patch_base[14] : 0,
                      avail > 13 ? (uint8_t)patch_base[15] : 0,
                      avail > 14 ? (uint8_t)patch_base[16] : 0,
                      avail > 15 ? (uint8_t)patch_base[17] : 0);
            }
        }

        /* Step 4: Re-stamp the APP11 marker and length field.
         *
         * The HW JPEG encoder or DMA may overwrite a few bytes immediately
         * before mainbase.  Those bytes are part of the APP11 segment that
         * AppMarkerWriter placed to bridge the alignment gap between APPx
         * data and the HW stream base.  If the marker bytes (FF EB) are
         * corrupted, ExifInterface's saveJpegAttributes() will throw
         * "Invalid marker" because it encounters a non-0xFF byte where it
         * expects a marker prefix.
         *
         * Re-writing the 4-byte header (marker + length) after all
         * post-processing restores the segment so the JPEG stays valid.
         */
        {
            size_t app11sz = m_pAppWriter->GetApp11Size();
            if (app11sz >= JPEG_MARKER_SIZE + JPEG_SEGMENT_LENFIELD_SIZE) {
                /* APP11 marker position relative to the (possibly shifted) mainbase.
                 * patch_base          = mainbase + main_shift
                 * patch_base + 2      = app11end + main_shift  (= first byte after APP11)
                 * app11end - app11sz   = appXend               (= APP11 marker start)
                 * patch_base + 2 - app11sz = appXend + main_shift (shifted location)
                 */
                char *app11pos = patch_base + JPEG_MARKER_SIZE - (ssize_t)app11sz;
                uint16_t app11len = (uint16_t)(app11sz - JPEG_MARKER_SIZE);

                ALOGD("PRE-RESTAMP APP11 at off=%zd (sz=%zu): "
                      "%02X %02X %02X %02X  %02X %02X",
                      PTR_DIFF(m_pStreamBase, app11pos), app11sz,
                      (uint8_t)app11pos[0], (uint8_t)app11pos[1],
                      (uint8_t)app11pos[2], (uint8_t)app11pos[3],
                      (uint8_t)app11pos[4], (uint8_t)app11pos[5]);

                app11pos[0] = (char)0xFF;
                app11pos[1] = (char)0xEB;
                app11pos[2] = (char)((app11len >> 8) & 0xFF);
                app11pos[3] = (char)(app11len & 0xFF);
                /* Zero the body bytes (the dummy area = mainbase[0..1]) */
                for (size_t i = JPEG_MARKER_SIZE + JPEG_SEGMENT_LENFIELD_SIZE; i < app11sz; i++)
                    app11pos[i] = 0;

                ALOGD("Re-stamped APP11 at off=%zd: FF EB %02X %02X (len=%u)",
                      PTR_DIFF(m_pStreamBase, app11pos),
                      (uint8_t)app11pos[2], (uint8_t)app11pos[3], app11len);
            }
        }
    }

    m_nStreamSize += m_pAppWriter->CalculateAPPSize(thumblen) + mainlen;

    /*
     * m_nAppLength: The size of APP1 segment and APP4 segment including markers
     * getJpegSize(): size of the compressed stream of the main image
     * Note that 2 byte(size of SOI marker) is included in APP1 segment size.
     * Thus the size of SOI marker in front of the stream is not added.
     */
    ALOGD("Completed image compression (%zd(thumb %zu) bytes, HWFC? %d, BTB? %d)",
            mainlen, thumblen, TestState(STATE_HWFC_ENABLED), btb);

    m_pStreamBase[0] = 0xFF;
    m_pStreamBase[1] = 0xD8;

    /* ------------------------------------------------------------------
     * DIAGNOSTIC: Walk the full JPEG stream the same way ExifInterface's
     * saveJpegAttributes() does, so we can see exactly which marker
     * (if any) would cause "Invalid marker".
     * ------------------------------------------------------------------ */
    {
        size_t streamlen = m_nStreamSize;
        char *streambase = m_pStreamBase;
        size_t pos = 0;
        int limit = 48;  /* cap to avoid logspam */

        ALOGD("=== JPEG stream walk (streamlen=%zu) ===", streamlen);

        /* ExifInterface checks SOI first */
        if (pos + 1 < streamlen) {
            uint8_t b0 = (uint8_t)streambase[pos];
            uint8_t b1 = (uint8_t)streambase[pos + 1];
            if (b0 != 0xFF)
                ALOGD("  pos=%zu: EXPECTED SOI marker 0xFF, got 0x%02X *** FAIL ***", pos, b0);
            else if (b1 != 0xD8)
                ALOGD("  pos=%zu: EXPECTED SOI 0xD8, got 0x%02X *** FAIL ***", pos, b1);
            else
                ALOGD("  pos=%zu: SOI ok", pos);
            pos += 2;
        }

        /* Walk rest of stream (ExifInterface writes new APP1 then loops over remaining) */
        while (pos + 1 < streamlen && limit-- > 0) {
            uint8_t b0 = (uint8_t)streambase[pos];
            if (b0 != 0xFF) {
                ALOGD("  pos=%zu: *** NON-MARKER 0x%02X (ExifInterface throws Invalid marker) ***",
                      pos, b0);
                break;
            }
            uint8_t b1 = (uint8_t)streambase[pos + 1];
            if (b1 == 0xD8) {   /* SOI (should not appear mid-stream) */
                ALOGD("  pos=%zu: marker=SOI (0xD8) - unexpected mid-stream", pos);
                pos += 2;
                continue;
            }
            if (b1 == 0xD9) {  /* EOI */
                ALOGD("  pos=%zu: marker=EOI (0xD9)", pos);
                pos += 2;
                break;
            }
            if (b1 == 0xDA) {  /* SOS - ExifInterface copies rest and returns */
                ALOGD("  pos=%zu: marker=SOS (0xDA) - remaining=%zu bytes OK",
                      pos, streamlen - pos);
                break;
            }
            if (b1 >= 0xD0 && b1 <= 0xD7) {  /* RST0-RST7: no length field */
                ALOGD("  pos=%zu: marker=RST%d (no length) - unexpected before SOS", pos, b1-0xD0);
                pos += 2;
                continue;
            }
            /* All other markers: must have 2-byte length */
            if (pos + 3 >= streamlen) {
                ALOGD("  pos=%zu: marker=0x%02X but only %zu bytes remain (no length) *** FAIL ***",
                      pos, b1, streamlen - pos);
                break;
            }
            uint16_t seglen = (((uint8_t)streambase[pos + 2]) << 8) |
                               ((uint8_t)streambase[pos + 3]);
            if (seglen < 2) {
                ALOGD("  pos=%zu: marker=0x%02X len=%u < 2 *** INVALID LENGTH ***",
                      pos, b1, seglen);
                break;
            }
            if (pos + 2 + seglen > streamlen) {
                ALOGD("  pos=%zu: marker=0x%02X len=%u exceeds stream (%zu) *** TRUNCATED ***",
                      pos, b1, seglen, streamlen);
                /* Don't break - note and advance anyway for info */
            }
            /* If SOF0 or SOF2, extract and log the frame dimensions */
            if ((b1 == 0xC0 || b1 == 0xC2) && seglen >= 7) {
                uint16_t frame_h = (((uint8_t)streambase[pos + 5]) << 8) |
                                    ((uint8_t)streambase[pos + 6]);
                uint16_t frame_w = (((uint8_t)streambase[pos + 7]) << 8) |
                                    ((uint8_t)streambase[pos + 8]);
                ALOGD("  pos=%zu: marker=SOF%d len=%u -> frame %ux%u (body=%d bytes)",
                      pos, (b1 == 0xC0) ? 0 : 2, seglen, frame_w, frame_h, (int)seglen - 2);
            } else {
                ALOGD("  pos=%zu: marker=0x%02X len=%u (body=%d bytes)",
                      pos, b1, seglen, (int)seglen - 2);
            }
            pos += 2 + seglen;
        }

        if (limit <= 0)
            ALOGD("  ... (walk truncated at 48 segments)");
        ALOGD("=== end JPEG stream walk ===");
    }

    return m_nStreamSize;
}

/* The logic in WaitForHWFC() is the same with encode() */
ssize_t ExynosJpegEncoderForCamera::WaitForCompression()
{
    if (!TestState(STATE_HWFC_ENABLED))
        return m_nStreamSize;

    size_t thumblen = 0;
    ssize_t streamlen = GetCompressor().WaitForCompression(&thumblen);
    if (streamlen < 0)
        return streamlen;

    return FinishCompression(streamlen, thumblen);
}

bool ExynosJpegEncoderForCamera::GenerateThumbnailImage()
{
    if (!m_pLibCSC) {
        ALOGE("Unable to create thumbnail because of no LibCSC");
        return false;
    }

    int main_width, main_height;
    if (getSize(&main_width, &main_height) < 0) {
        ALOGE("Failed to get main image size");
        return false;
    }

    int v4l2Format = getColorFormat();

    if (!AllocThumbBuffer(v4l2Format))
        return false;

    ALOGD("Generating thumbnail image: %dx%d -> %dx%d",
          main_width, main_height, m_nThumbWidth, m_nThumbHeight);

    if (!m_pLibCSC->set_src_format(main_width, main_height, V4L2FMT2HALFMT(v4l2Format))) {
        ALOGE("Failed to configure the main image format to LibCSC");
        return false;
    }

    // The source format for thumbnail compression is always NV12
    if (!m_pLibCSC->set_dst_format(m_nThumbWidth, m_nThumbHeight, V4L2FMT2HALFMT(v4l2Format))) {
        ALOGE("Failed to configure the target image format to LibCSC");
        return false;
    }

    int len_srcbufs[3] = {0, 0, 0};
    void *srcbufs[3] = {NULL, NULL, NULL};
    int memtype;

    if (checkInBufType() == JPEG_BUF_TYPE_USER_PTR) {
        char *bufs[3];
        if (getInBuf(bufs, len_srcbufs, 3) < 0) {
            ALOGE("Failed to retrieve the main image buffers");
            return false;
        }
        memtype = V4L2_MEMORY_USERPTR;
        srcbufs[0] = reinterpret_cast<void *>(bufs[0]);
        srcbufs[1] = reinterpret_cast<void *>(bufs[1]);
        srcbufs[2] = reinterpret_cast<void *>(bufs[2]);
    } else { // mainbuftype == JPEG_BUF_TYPE_DMA_BUF
        int bufs[3];
        if (getInBuf(bufs, len_srcbufs, 3) < 0) {
            ALOGE("Failed to retrieve the main image buffers");
            return false;
        }
        memtype = V4L2_MEMORY_DMABUF;
        srcbufs[0] = reinterpret_cast<void *>(bufs[0]);
        srcbufs[1] = reinterpret_cast<void *>(bufs[1]);
        srcbufs[2] = reinterpret_cast<void *>(bufs[2]);
    }

    if (!m_pLibCSC->set_src_buffer(srcbufs, memtype)) {
        ALOGE("Failed to configure the main image buffers to LibCSC");
        return false;
    }

    void *dstbuf[3] = {NULL, NULL, NULL};
    dstbuf[0] = reinterpret_cast<void *>(m_fdIONThumbImgBuffer);
    if (!m_pLibCSC->set_dst_buffer(dstbuf, V4L2_MEMORY_DMABUF)) {
        ALOGE("Failed to configure the thumbnail source buffer to LibCSC");
        return false;
    }

    if (!m_pLibCSC->convert()) {
        ALOGE("Failed to convert the main image to thumbnail with LibCSC");
        return false;
    }

    return true;
}

size_t ExynosJpegEncoderForCamera::CompressThumbnail()
{
    unsigned int v4l2Format = getColorFormat();
    int buftype = checkInBufType();

    if (IsThumbGenerationNeeded()) {
        if (!GenerateThumbnailImage())
            return 0;

        // libcsc output configured by this class is always NV21.
        v4l2Format = getColorFormat();
        buftype = JPEG_BUF_TYPE_DMA_BUF;
        // reduced setInBuf2()
        m_fdThumbnailImageBuffer[0] = m_fdIONThumbImgBuffer;
        m_szThumbnailImageLen[0] = m_szIONThumbImgBuffer;
    }

    return CompressThumbnailOnly(m_pAppWriter->GetMaxThumbnailSize(), m_nThumbQuality, v4l2Format, buftype);
}

bool ExynosJpegEncoderForCamera::AllocThumbBuffer(int v4l2Format)
{
    if (m_fdIONClient < 0) {
        ALOGE("ION client is not created");
        return false;
    }

    size_t thumbbufsize = GetImageLength(m_nThumbWidth, m_nThumbHeight, v4l2Format);
    if (thumbbufsize == 0) {
        ALOGE("Unsupported V4L2 format %#X for thumbnail", v4l2Format);
        return false;
    }

    if (m_fdIONThumbImgBuffer >= 0) {
        if (m_szIONThumbImgBuffer >= thumbbufsize)
            return true;

        if (m_pIONThumbImgBuffer != NULL)
            munmap(m_pIONThumbImgBuffer, m_szIONThumbImgBuffer);

        close(m_fdIONThumbImgBuffer);

        m_fdIONThumbImgBuffer = -1;
        m_pIONThumbImgBuffer = NULL;
        m_szIONThumbImgBuffer = 0;
    }

    if (ion_alloc_fd(m_fdIONClient, thumbbufsize, 0, ION_HEAP_SYSTEM_MASK, 0, &m_fdIONThumbImgBuffer) < 0) {
        ALOGERR("Failed to allocate %zu bytes for NV12 %ux%u", thumbbufsize, m_nThumbHeight, m_nThumbWidth);
        m_fdIONThumbImgBuffer = -1;
        return false;
    }

    m_szIONThumbImgBuffer = thumbbufsize;

    return AllocThumbJpegBuffer();
}

bool ExynosJpegEncoderForCamera::AllocThumbJpegBuffer()
{
    if (m_fdIONClient < 0) {
        ALOGE("ION client is not created");
        return false;
    }

    size_t thumbbufsize = m_nThumbHeight * m_nThumbWidth * 3;

    if (m_pIONThumbJpegBuffer) {
        if (m_szIONThumbJpegBuffer >= thumbbufsize)
            return true;

        munmap(m_pIONThumbJpegBuffer, m_szIONThumbJpegBuffer);

        m_szIONThumbJpegBuffer = 0;
        m_pIONThumbJpegBuffer = NULL;
    }

    int fd = -1;
    if (ion_alloc_fd(m_fdIONClient, thumbbufsize, 0, ION_HEAP_SYSTEM_MASK,
                            ION_FLAG_CACHED | ION_FLAG_CACHED_NEEDS_SYNC, &fd) < 0) {
        ALOGERR("Failed to allocate %zu bytes for thumbnail stream buffer of %ux%u",
                thumbbufsize, m_nThumbHeight, m_nThumbWidth);
        return false;
    }

    m_pIONThumbJpegBuffer = reinterpret_cast<char *>(
                        mmap(NULL, thumbbufsize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    close(fd);
    if (m_pIONThumbJpegBuffer == MAP_FAILED) {
        ALOGERR("Failed to map thumbnail stream buffer (%zu bytes)", thumbbufsize);

        m_pIONThumbJpegBuffer = NULL;
    } else {
        m_szIONThumbJpegBuffer = thumbbufsize;
    }

    return m_pIONThumbJpegBuffer != NULL;
}

size_t ExynosJpegEncoderForCamera::CompressThumbnailOnly(size_t limit, int quality,
                                                         unsigned int v4l2Format, int src_buftype)
{
    if (!m_phwjpeg4thumb->SetImageFormat(v4l2Format, m_nThumbWidth, m_nThumbHeight)) {
        ALOGE("Failed to configure thumbnail source image format to %#010x, %ux%u",
              v4l2Format, m_nThumbWidth, m_nThumbHeight);
        return 0;
    }

    unsigned int num_buffers = 1;
    switch (v4l2Format) {
        case V4L2_PIX_FMT_YUV420M:
        case V4L2_PIX_FMT_YVU420M:
            num_buffers++;
            [[fallthrough]];
        case V4L2_PIX_FMT_NV12M:
        case V4L2_PIX_FMT_NV21M:
            num_buffers++;
    }

    if (src_buftype == JPEG_BUF_TYPE_USER_PTR) {
        if (!m_phwjpeg4thumb->SetImageBuffer(m_pThumbnailImageBuffer,
                                    m_szThumbnailImageLen, num_buffers)) {
            ALOGE("Failed to configure thumbnail buffers(userptr) for thumbnail");
            return 0;
        }
    } else { // JPEG_BUF_TYPE_DMA_BUF
        if (!m_phwjpeg4thumb->SetImageBuffer(m_fdThumbnailImageBuffer,
                                    m_szThumbnailImageLen, num_buffers)) {
            ALOGE("Failed to configure thumbnail buffers(dmabuf) for thumbnail");
            return 0;
        }
    }

    if (!m_phwjpeg4thumb->SetJpegBuffer(m_pIONThumbJpegBuffer, m_szIONThumbJpegBuffer)) {
        ALOGE("Failed to configure thumbnail stream buffer (addr %p, size %zu)",
                m_pIONThumbJpegBuffer, m_szIONThumbJpegBuffer);
        return 0;
    }

    // Since the compressed stream of the thumbnail image is to be embedded in
    // APP1 segment, at the end of Exif metadata, the length of the stream should
    // not exceed the maximum length of a segment, 64KB minus the length of Exif
    // metadata. If the stream length is too large, repeat the compression until
    // the length become proper to embed.
    while (quality >= 20) {
        if (!m_phwjpeg4thumb->SetQuality(quality)) {
            ALOGE("Failed to configure thumbnail quality factor %u", quality);
            return 0;
        }

        ssize_t thumbsize = m_phwjpeg4thumb->Compress();
        if (thumbsize < 0) {
            ALOGE("Failed to compress thumbnail");
            return 0;
        }

        thumbsize = RemoveTrailingDummies(m_pIONThumbJpegBuffer, thumbsize);
        if (static_cast<size_t>(thumbsize) > limit) {
            quality = min(50, quality - 10);
            ALOGI_IF(quality >= 20,
                     "Too large thumbnail stream size %zu. Retrying with quality factor %d...",
                     thumbsize, quality);
        } else {
            return thumbsize;
        }
    }

    ALOG_ASSERT(false, "It should never reach here");
    ALOGE("Thumbnail compression finally failed");

    return 0;
}

int ExynosJpegEncoderForCamera::setInBuf2(int *piBuf, int *iSize)
{
    NoThumbGenerationNeeded();

    if (!EnsureFormatIsApplied())
        return -1;

    CHWJpegCompressor &hwjpeg = GetCompressor();
    unsigned int num_buffers = 3;
    if (!hwjpeg.GetImageBufferSizes(m_szThumbnailImageLen, &num_buffers)) {
        ALOGE("Failed to get image buffer sizes");
        return -1;
    }

    for (unsigned int i = 0; i < num_buffers; i++) {
        m_szThumbnailImageLen[i] = iSize[i];
        m_fdThumbnailImageBuffer[i] = piBuf[i];
    }

    if (IsBTBCompressionSupported() &&
            !hwjpeg.SetImageBuffer2(m_fdThumbnailImageBuffer, m_szThumbnailImageLen, num_buffers)) {
        ALOGE("Failed to configure thumbnail buffers");
        return -1;
    }

    m_fThumbBufferType = JPEG_BUF_TYPE_DMA_BUF;

    return 0;
}

int ExynosJpegEncoderForCamera::setInBuf2(char **pcBuf, int *iSize)
{
    NoThumbGenerationNeeded();

    if (!EnsureFormatIsApplied())
        return -1;

    CHWJpegCompressor &hwjpeg = GetCompressor();
    unsigned int num_buffers = 3;
    if (!hwjpeg.GetImageBufferSizes(m_szThumbnailImageLen, &num_buffers)) {
        ALOGE("Failed to get image buffer sizes");
        return -1;
    }

    for (unsigned int i = 0; i < num_buffers; i++) {
        m_szThumbnailImageLen[i] = iSize[i];
        m_pThumbnailImageBuffer[i] = pcBuf[i];
    }

    if (IsBTBCompressionSupported() &&
            !hwjpeg.SetImageBuffer2(m_pThumbnailImageBuffer, m_szThumbnailImageLen, num_buffers)) {
        ALOGE("Failed to configure thumbnail buffers");
        return -1;
    }

    m_fThumbBufferType = JPEG_BUF_TYPE_USER_PTR;

    return 0;
}

size_t ExynosJpegEncoderForCamera::GetThumbnailImage(char *buffer, size_t buflen)
{
    if (m_fdIONThumbImgBuffer < 0) {
        ALOGE("No internal thumbnail buffer is allocated");
        return 0;
    }

    size_t thumbbufsize = GetImageLength(m_nThumbWidth, m_nThumbHeight, getColorFormat());
    if (buflen < thumbbufsize) {
        ALOGE("Too small buffer %zu (thumbnail image size %zu)", buflen, thumbbufsize);
        return 0;
    }

    ALOG_ASSERT(m_szIONThumbImgBuffer >= thumbbufsize,
                "m_szIONThumbImgBuffer(%zu) is smaller than the thumbnail (%zu)",
                m_szIONThumbImgBuffer, thumbbufsize);
    if (m_pIONThumbImgBuffer == NULL) {
        m_pIONThumbImgBuffer = reinterpret_cast<char *>(mmap(
                    NULL, m_szIONThumbImgBuffer, PROT_READ, MAP_SHARED, m_fdIONThumbImgBuffer, 0));
        if (m_pIONThumbImgBuffer == MAP_FAILED) {
            m_pIONThumbImgBuffer = NULL;
            ALOGERR("Failed to map thumbnail image buffer (%zu bytes)", m_szIONThumbImgBuffer);
            return 0;
        }
    }

    memcpy(buffer, m_pIONThumbImgBuffer, thumbbufsize);

    ALOGD("Copied thumbnail image to %p (%zu bytes)", buffer, thumbbufsize);

    return m_szIONThumbImgBuffer;
}

int ExynosJpegEncoderForCamera::destroy()
{
    GetCompressor().Release();
    return 0;
}
