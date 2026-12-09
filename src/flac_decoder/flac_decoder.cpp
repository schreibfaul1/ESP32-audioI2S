/*
 * flac_decoder.cpp
 * Java source code from https://www.nayuki.io/page/simple-flac-implementation
 * adapted to ESP32
 *
 * Created on: 03,07.2020
 * Updated on: 26.11.2026
 *
 * Author: Wolle
 *
 */
#include "flac_decoder.h"

namespace {
constexpr uint32_t FLAC_MAX_VORBIS_VENDOR_LENGTH = 1024;
constexpr uint32_t FLAC_MAX_VORBIS_COMMENT_ENTRY_LENGTH = 1024 * 1024;
} // namespace

//----------------------------------------------------------------------------------------------------------------------
//          FLAC INI SECTION
//----------------------------------------------------------------------------------------------------------------------

bool FlacDecoder::init(size_t outBuffSize) {
    if (!FLACFrameHeader.alloc_array(1, "FLACFrameHeader")) {
        FLAC_LOG_ERROR("not enough memory to allocate FLAC frame header");
        m_valid = false;
        return false;
    }
    if (!FLACFrameHeader.valid()) {
        FLAC_LOG_ERROR("FLAC frame header allocation returned invalid pointer");
        m_valid = false;
        return false;
    }
    if (!FLACMetadataBlock.alloc_array(1, "FLACMetadataBlock")) {
        FLAC_LOG_ERROR("not enough memory to allocate FLAC metadata block");
        FLACFrameHeader.reset();
        m_valid = false;
        return false;
    }
    if (!FLACMetadataBlock.valid()) {
        FLAC_LOG_ERROR("FLAC metadata block allocation returned invalid pointer");
        FLACFrameHeader.reset();
        m_valid = false;
        return false;
    }
    m_continued.buffer.alloc(UINT16_MAX + 1, "m_continued_buffer");
    if (!m_continued.buffer.valid()) {
        FLAC_LOG_ERROR("m_continued_buffer oom");
        return false;
    }

    clear();
    setDefaults();
    m_valid = true;
    m_outBuffSize = outBuffSize;
    return true;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void FlacDecoder::clear() {
    FLACFrameHeader.zero_mem();
    FLACMetadataBlock.zero_mem();

    m_samplesBuffer[0].clear();
    m_samplesBuffer[1].clear();
    coefs.clear();
    m_ogg_items.segment_table.clear();
    m_flacStatus = DECODE_FRAME;
    return;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void FlacDecoder::reset() {
    FLACFrameHeader.reset();
    FLACMetadataBlock.reset();
    m_flacStreamTitle.reset();
    m_flacVendorString.reset();
    resetFlacPictureState();
    m_samplesBuffer[0].reset();
    m_samplesBuffer[1].reset();
    coefs.clear();
    m_ogg_items.reset();
    m_valid = false;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void FlacDecoder::resetFlacPictureState() {
    m_flacBlockPicItem.clear();

    m_flacBlockPicLen = 0;
    m_flacBlockPicPos = 0;
    m_flacBlockPicLenUntilFrameEnd = 0;
    m_flacRemainBlockPicLen = 0;
    m_flacRemainPictureBlock = 0;

    m_f_flacNewMetadataBlockPicture = false;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void FlacDecoder::setDefaults() {
    coefs.clear();
    m_ogg_items.reset();
    m_flacBlockPicItem.clear();
    m_flacRemainPictureBlock = 0;
    m_flac_bitBuffer = 0;
    m_flacBitrate = 0;
    m_flacBlockPicLenUntilFrameEnd = 0;
    m_flacCurrentFilePos = 0;
    m_flacBlockPicPos = 0;
    m_flacBlockPicLen = 0;
    m_flacRemainBlockPicLen = 0;
    m_flacAudioDataStart = 0;
    m_numOfOutSamples = 0;
    m_offset = 0;
    m_granulePosition = 0;
    m_flacValidSamples = 0;
    m_rIndex = 0;
    m_flacStatus = DECODE_FRAME;
    m_flacCompressionRatio = 0;
    m_flacBitBufferLen = 0;
    m_f_oggFirstPage = false;
    m_f_oggContinuedPage = false;
    m_f_oggLastPage = false;
    m_f_oggContinuedPacket = false;
    m_flac_pageSegments = 0;
    m_f_flacNewStreamtitle = false;
    m_f_flacFirstCall = true;
    m_isOGG = false;
    m_f_isisAudioDecoding = false;
    m_f_lastMetaDataBlock = false;
    m_f_flacNewMetadataBlockPicture = false;
    m_f_bitReaderError = false;
    m_nBytes = 0;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void FlacDecoder::dropTransientOggState() {
    // Confirmed parser failure or a new logical stream. Codebooks, floors, and the
    // DSP object stay: setDefaults() would destroy them, and one bad audio packet
    // must not force a new header chain. lastSegmentTable keeps its allocation.
    m_ogg_items.segment_table.clear();
    //    m_ogg_items.bytes_consumed_from_other = 0;
    m_ogg_items.data_ptr = nullptr;
    m_ogg_items.lastSegmentTableLen = 0;
    m_f_oggFirstPage = false;
    m_f_oggContinuedPage = false;
    m_f_oggContinuedPacket = false;
    m_f_oggLastPage = false;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
bool FlacDecoder::isValid() {
    return m_valid;
}
//----------------------------------------------------------------------------------------------------------------------
//            B I T R E A D E R
//----------------------------------------------------------------------------------------------------------------------

uint32_t FlacDecoder::readUint(uint8_t nBits, int32_t* bytesLeft) {

    while (m_flacBitBufferLen < nBits) {
        uint8_t temp = *(m_flacInptr + m_rIndex);
        m_rIndex++;
        (*bytesLeft)--;
        if (*bytesLeft == -1) {
            FLAC_LOG_ERROR("bitreader is negative");
            break;
        }
        m_flac_bitBuffer = (m_flac_bitBuffer << 8) | temp;
        m_flacBitBufferLen += 8;
    }
    m_flacBitBufferLen -= nBits;
    uint32_t result = m_flac_bitBuffer >> m_flacBitBufferLen;
    if (nBits < 32) result &= m_mask[nBits];
    return result;
}

void FlacDecoder::alignToByte() {
    m_flacBitBufferLen -= m_flacBitBufferLen % 8;
}
//----------------------------------------------------------------------------------------------------------------------
//              F L A C - D E C O D E R
//----------------------------------------------------------------------------------------------------------------------
void FlacDecoder::setRawBlockParams(uint8_t channels, uint32_t sampleRate, uint8_t BPS, uint32_t tsis, uint32_t AuDaLength) {
    FLAC_LOG_DEBUG("channels {}, sampleRate {}, BPS {}, tsis {}, AuDaLength {}", channels, sampleRate, BPS, tsis, AuDaLength);
    FLACMetadataBlock->numChannels = channels;
    FLACMetadataBlock->sampleRate = sampleRate;
    FLACMetadataBlock->bitsPerSample = BPS;
    FLACMetadataBlock->totalSamples = tsis; // total samples in stream
    FLACMetadataBlock->audioDataLength = AuDaLength;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void FlacDecoder::decoderReset() { // set var to default
    setDefaults();
    clear();
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int32_t FlacDecoder::findSyncWord(uint8_t* buf, int32_t nBytes) {

    // FLAC CRC-8 table (polynomial 0x07, initial value 0)
    static const uint8_t FLAC_CRC8_TABLE[256] = {
        0x00, 0x07, 0x0E, 0x09, 0x1C, 0x1B, 0x12, 0x15, 0x38, 0x3F, 0x36, 0x31, 0x24, 0x23, 0x2A, 0x2D, 0x70, 0x77, 0x7E, 0x79, 0x6C, 0x6B, 0x62, 0x65, 0x48, 0x4F, 0x46, 0x41, 0x54, 0x53, 0x5A, 0x5D,
        0xE0, 0xE7, 0xEE, 0xE9, 0xFC, 0xFB, 0xF2, 0xF5, 0xD8, 0xDF, 0xD6, 0xD1, 0xC4, 0xC3, 0xCA, 0xCD, 0x90, 0x97, 0x9E, 0x99, 0x8C, 0x8B, 0x82, 0x85, 0xA8, 0xAF, 0xA6, 0xA1, 0xB4, 0xB3, 0xBA, 0xBD,
        0xC7, 0xC0, 0xC9, 0xCE, 0xDB, 0xDC, 0xD5, 0xD2, 0xFF, 0xF8, 0xF1, 0xF6, 0xE3, 0xE4, 0xED, 0xEA, 0xB7, 0xB0, 0xB9, 0xBE, 0xAB, 0xAC, 0xA5, 0xA2, 0x8F, 0x88, 0x81, 0x86, 0x93, 0x94, 0x9D, 0x9A,
        0x27, 0x20, 0x29, 0x2E, 0x3B, 0x3C, 0x35, 0x32, 0x1F, 0x18, 0x11, 0x16, 0x03, 0x04, 0x0D, 0x0A, 0x57, 0x50, 0x59, 0x5E, 0x4B, 0x4C, 0x45, 0x42, 0x6F, 0x68, 0x61, 0x66, 0x73, 0x74, 0x7D, 0x7A,
        0x89, 0x8E, 0x87, 0x80, 0x95, 0x92, 0x9B, 0x9C, 0xB1, 0xB6, 0xBF, 0xB8, 0xAD, 0xAA, 0xA3, 0xA4, 0xF9, 0xFE, 0xF7, 0xF0, 0xE5, 0xE2, 0xEB, 0xEC, 0xC1, 0xC6, 0xCF, 0xC8, 0xDD, 0xDA, 0xD3, 0xD4,
        0x69, 0x6E, 0x67, 0x60, 0x75, 0x72, 0x7B, 0x7C, 0x51, 0x56, 0x5F, 0x58, 0x4D, 0x4A, 0x43, 0x44, 0x19, 0x1E, 0x17, 0x10, 0x05, 0x02, 0x0B, 0x0C, 0x21, 0x26, 0x2F, 0x28, 0x3D, 0x3A, 0x33, 0x34,
        0x4E, 0x49, 0x40, 0x47, 0x52, 0x55, 0x5C, 0x5B, 0x76, 0x71, 0x78, 0x7F, 0x6A, 0x6D, 0x64, 0x63, 0x3E, 0x39, 0x30, 0x37, 0x22, 0x25, 0x2C, 0x2B, 0x06, 0x01, 0x08, 0x0F, 0x1A, 0x1D, 0x14, 0x13,
        0xAE, 0xA9, 0xA0, 0xA7, 0xB2, 0xB5, 0xBC, 0xBB, 0x96, 0x91, 0x98, 0x9F, 0x8A, 0x8D, 0x84, 0x83, 0xDE, 0xD9, 0xD0, 0xD7, 0xC2, 0xC5, 0xCC, 0xCB, 0xE6, 0xE1, 0xE8, 0xEF, 0xFA, 0xFD, 0xF4, 0xF3};

    // Correct FLAC UTF-8 parsing (shortened UTF-8 for frame/sample numbers)
    auto parseFlacUtf8 = [&](const uint8_t* p, uint64_t& value) -> int {
        value = 0;
        uint8_t c = p[0];

        // Single byte: 0xxxxxxx
        if ((c & 0x80) == 0) {
            value = c;
            return 1;
        }

        // 10xxxxxx is never a valid start
        if ((c & 0xC0) == 0x80) { return 0; }

        int     len = 0;
        uint8_t mask = 0;

        // Determine length and mask
        if ((c & 0xE0) == 0xC0) { // 110xxxxx
            len = 2;
            mask = 0x1F;
        } else if ((c & 0xF0) == 0xE0) { // 1110xxxx
            len = 3;
            mask = 0x0F;
        } else if ((c & 0xF8) == 0xF0) { // 11110xxx
            len = 4;
            mask = 0x07;
        } else if ((c & 0xFC) == 0xF8) { // 111110xx
            len = 5;
            mask = 0x03;
        } else if ((c & 0xFE) == 0xFC) { // 1111110x
            len = 6;
            mask = 0x01;
        } else if (c == 0xFE) { // 11111110
            len = 7;
            mask = 0x00;
        } else {
            return 0; // Invalid
        }

        // Start value from first byte
        value = c & mask;

        // Process continuation bytes
        for (int i = 1; i < len; i++) {
            uint8_t b = p[i];
            // Each continuation byte must be 10xxxxxx
            if ((b & 0xC0) != 0x80) { return 0; }
            value = (value << 6) | (b & 0x3F);
        }

        // FLAC Limit: max 36 Bit
        if (value >= (1ULL << 36)) { return 0; }

        return len;
    };

    // CRC-8 calculation with table
    auto checkHeaderCRC8 = [&](const uint8_t* hdr, int header_len) -> bool {
        if (header_len < 2) return false;

        uint8_t expected = hdr[header_len - 1];
        uint8_t crc = 0;

        for (int i = 0; i < header_len - 1; i++) { crc = FLAC_CRC8_TABLE[crc ^ hdr[i]]; }
        return crc == expected;
    };

    // OggS Wrapper Check
    int32_t i = FLAC_specialIndexOf(buf, "OggS", nBytes);
    if (i == 0) {
        m_f_bitReaderError = false;
        return 0;
    }

    if (m_isOGG && i > 0) {
        m_f_bitReaderError = false;
        return i;
    }

    // FLAC native search
    for (int32_t i = 0; i < nBytes - 16; i++) { // Less than 16 bytes for full download

        // 1. Sync check (14 bits): 0xFFF8 bis 0xFFFF im ersten Word
        if (buf[i] != 0xFF || (buf[i + 1] & 0xFC) != 0xF8) { continue; }

        // Optional: Prevent split sync (if previous byte was 0xFF)
        if (i > 0 && buf[i - 1] == 0xFF) { continue; }

        // 2. Extract header fields
        uint8_t b2 = buf[i + 2];
        uint8_t b3 = buf[i + 3];

        uint8_t blocksize_code = (b2 >> 4) & 0x0F;
        uint8_t samplerate_code = b2 & 0x0F;
        uint8_t channel_assign = (b3 >> 4) & 0x0F;
        uint8_t bps_code = (b3 >> 1) & 0x07;
        uint8_t reserved_bit = b3 & 0x01;

        // 3. Plausibility checks
        if (reserved_bit) continue;
        if (blocksize_code == 0) continue;
        if (samplerate_code == 0x0F) continue;
        if (channel_assign > 10) continue;
        if (bps_code == 0 || bps_code == 7) continue;

        // 4. UTF-8 frame/sample number parsen
        uint64_t frameNum;
        int      utf8_len = parseFlacUtf8(&buf[i + 4], frameNum);
        if (utf8_len == 0) continue;

        // 5.calculate header length
        int header_len = 4 + utf8_len; // Sync(2) + Header(2) + UTF8

        // extra blocksize bytes (Big-Endian)
        if (blocksize_code == 6) {
            header_len += 1; // 8-Bit
        } else if (blocksize_code == 7) {
            header_len += 2; // 16-Bit
        }

        // Extra Samplerate Bytes (Big-Endian)
        if (samplerate_code == 12) {
            header_len += 1; // 8-Bit kHz
        } else if (samplerate_code == 13) {
            header_len += 2; // 16-Bit Hz
        } else if (samplerate_code == 14) {
            header_len += 2; // 16-bit kHz
        }

        header_len += 1; // CRC-8 Byte

        // chack if header is completely in buffer
        if (i + header_len > nBytes) continue;

        // 6. validate CRC-8
        if (!checkHeaderCRC8(&buf[i], header_len)) continue;

        // found valid sync!
        if (i > 0) { decoderReset(); }
        return i;
    }
    return -1;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
bool FlacDecoder::FLACFindMagicWord(unsigned char* buf, int32_t nBytes) {
    int32_t idx = FLAC_specialIndexOf(buf, "fLaC", nBytes);
    if (idx > 0) { // Metadatablock follows
        idx += 4;
        bool     lmdbf = ((buf[idx + 1] & 0x80) == 0x80);                          // Last-metadata-block flag
        uint8_t  bt = (buf[idx + 1] & 0x7F);                                       // block type
        uint32_t lomd = (buf[idx + 2] << 16) + (buf[idx + 3] << 8) + buf[idx + 4]; // Length of metadata to follow

        (void)lmdbf;
        (void)bt;
        (void)lomd;
        // FLAC_LOG_INFO("Last-metadata-block flag: {}", lmdbf);
        // FLAC_LOG_INFO("block type: {}", bt);
        // FLAC_LOG_INFO("Length (in bytes) of metadata to follow: {}", lomd);
        return true;
    }
    return false;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
const char* FlacDecoder::getStreamTitle() {
    if (m_f_flacNewStreamtitle) {
        m_f_flacNewStreamtitle = false;
        return m_flacStreamTitle.get();
    }
    return NULL;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
const char* FlacDecoder::whoIsIt() {
    return "FLAC";
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int32_t FlacDecoder::parseOGG(uint8_t* inbuf, int32_t* bytesLeft) {
    // reference https://www.xiph.org/ogg/doc/rfc3533.txt

    int32_t idx = FLAC_specialIndexOf(inbuf, "OggS", 6);

    if (idx < 0) {
        FLAC_LOG_ERROR("Flac decoder asyncron, \"OggS\" not found");
        return FLAC_ERR;
    }

    if (idx != 0) {
        if (m_f_oggContinuedPage) {
            FLAC_LOG_ERROR("Flac decoder asyncron, \"OggS\" not found");
            return FLAC_ERR;
        }
        inbuf += idx;
        *bytesLeft -= idx;
        m_flacCurrentFilePos += idx;
    }

    uint8_t version = *(inbuf + 4);
    (void)version;
    uint8_t headerType = *(inbuf + 5);
    (void)headerType;
    // A new BOS drops the previous page's packet assembly before any of its
    // segments are queued. A continued page of the same stream is not BOS and
    // must keep lastSegmentTableLen for the real cross-page packet.
    const bool continuedPage = headerType & 0x01;             // set: packet continued from the previous page
    const bool firstPage = headerType & 0x02;                 // set: first page of a logical bitstream (bos)
    const bool lastPage = headerType & 0x04;                  // set: last page of a logical bitstream (eos)
    if (firstPage) { dropTransientOggState(); }               //
    uint64_t granulePosition = (uint64_t)*(inbuf + 13) << 56; // granule_position: an 8 Byte field containing -
    granulePosition += (uint64_t)*(inbuf + 12) << 48;         // position information. For an audio stream, it MAY
    granulePosition += (uint64_t)*(inbuf + 11) << 40;         // contain the total number of PCM samples encoded
    granulePosition += (uint64_t)*(inbuf + 10) << 32;         // after including all frames finished on this page.
    granulePosition |= (uint64_t)inbuf[9] << 24;              // This is a hint for the decoder and gives it some timing
    granulePosition += *(inbuf + 8) << 16;                    // and position information. A special value of -1 (in two's
    granulePosition += *(inbuf + 7) << 8;                     // complement) indicates that no packets finish on this page.
    granulePosition += *(inbuf + 6);                          //
    m_granulePosition = granulePosition;                      //
    uint32_t bitstreamSerialNr = (uint32_t)inbuf[17] << 24;   // bitsm_ogg_itemstream_serial_number: a 4 Byte field containing the
    bitstreamSerialNr |= (uint32_t)inbuf[16] << 16;           // unique serial number by which the logical bitstream
    bitstreamSerialNr |= (uint32_t)inbuf[15] << 8;            // is identified.
    bitstreamSerialNr |= (uint32_t)inbuf[14];                 //
    (void)bitstreamSerialNr;                                  //
    uint32_t pageSequenceNr = (uint32_t)inbuf[21] << 24;      // page_sequence_number: a 4 Byte field containing the sequence
    pageSequenceNr |= (uint32_t)inbuf[20] << 16;              // number of the page so the decoder can identify page loss
    pageSequenceNr |= (uint32_t)inbuf[19] << 8;               // This sequence number is increasing on each logical bitstream
    pageSequenceNr |= (uint32_t)inbuf[18];
    (void)pageSequenceNr;
    uint32_t CRCchecksum = (uint32_t)inbuf[25] << 24;
    CRCchecksum |= (uint32_t)inbuf[24] << 16;
    CRCchecksum |= (uint32_t)inbuf[23] << 8;
    CRCchecksum |= (uint32_t)inbuf[22];
    (void)CRCchecksum;
    uint8_t pageSegments = *(inbuf + 26); // giving the number of segment entries
    // read the segment table (contains pageSegments bytes),  1...251: Length of the frame in bytes,
    // 255: A second byte is needed.  The total length is first_byte + second byte

    for (int32_t i = 0; i < pageSegments; i++) {
        int32_t n = *(inbuf + 27 + i);
        while (*(inbuf + 27 + i) == 255) {
            i++;
            if (i == pageSegments) break;
            n += *(inbuf + 27 + i);
        }
        m_ogg_items.segment_table.push_back(n);
    }
    m_f_oggContinuedPacket = (pageSegments > 0 && inbuf[27 + pageSegments - 1] == 255);

    // for(int32_t i = 0; i< m_flacSegmTableVec.size(); i++){FLAC_LOG_INFO("{}", m_flacSegmTableVec[i]);}

    uint32_t headerSize = pageSegments + 27;

    if (firstPage || continuedPage || lastPage) {
        // FLAC_LOG_INFO("firstPage {}  continuedPage {}  lastPage {}", firstPage, continuedPage, lastPage);
    }

    *bytesLeft -= headerSize;
    inbuf += headerSize;
    m_flacCurrentFilePos += headerSize;

    m_f_oggFirstPage = firstPage;
    m_f_oggContinuedPage = continuedPage;
    m_f_oggLastPage = lastPage;

    if (firstPage) m_flacPageNr = FLAC_IDENTIFICATION_HEADER;

    return FLAC_PARSE_OGG_DONE; // no error
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
std::vector<uint32_t> FlacDecoder::getMetadataBlockPicture() {
    if (m_f_flacNewMetadataBlockPicture) {
        m_f_flacNewMetadataBlockPicture = false;
        return m_flacBlockPicItem;
    }
    return m_flacBlockPicItem;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int32_t FlacDecoder::parseFlacFirstPacket(uint8_t* inbuf, int16_t nBytes) { // 4.2.2. Identification header   https://xiph.org/flac/ogg_mapping.html

    int32_t ret = 0;
    int32_t idx = FLAC_specialIndexOf(inbuf, "fLaC", nBytes);

    if (idx >= 0) { // FLAC signature found
        ret = idx + 4;
    } else {
        if (m_isOGG && m_granulePosition == 0) {
            // FLAC_LOG_INFO("FLAC_OGG_PAGEHEADER found");
            return FLAC_OGG_PAGEHEADER;
        }
        FLAC_LOG_ERROR("Flac signature \"fLaC\" not found");
        ret = FLAC_ERR;
    }
    return ret;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int32_t FlacDecoder::parseMetaDataBlockHeader(uint8_t* inbuf, int32_t nBytes) {

    int8_t                    ret = FLAC_PARSE_OGG_DONE;
    uint32_t                  pos = 0;
    int32_t                   blockLength = 0;
    uint16_t                  minBlocksize = 0;
    uint16_t                  maxBlocksize = 0;
    uint32_t                  minFrameSize = 0;
    uint32_t                  maxFrameSize = 0;
    uint32_t                  sampleRate = 0;
    uint32_t                  vendorLength = 0;
    uint32_t                  commemtStringLength = 0;
    uint32_t                  userCommentListLength = 0;
    uint8_t                   nrOfChannels = 0;
    uint8_t                   bitsPerSample = 0;
    uint64_t                  totalSamplesInStream = 0;
    uint8_t                   mdBlockHeader = 0;
    uint8_t                   blockType = 0;
    std::vector<ps_ptr<char>> vb(8); // vorbis comment

    auto readLE32 = [](const uint8_t* p) -> uint32_t { return ((uint32_t)p[0]) | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); };

    auto isVorbisField = [&](const uint8_t* comment, uint32_t commentLength, const char* upper, const char* lower, uint32_t valueOffset) -> bool {
        if (commentLength < valueOffset) return false;
        return (FLAC_specialIndexOf((uint8_t*)comment, upper, valueOffset) == 0) || (FLAC_specialIndexOf((uint8_t*)comment, lower, valueOffset) == 0);
    };

    auto assignVorbisValue = [](ps_ptr<char>& dst, const uint8_t* comment, uint32_t commentLength, uint32_t valueOffset) -> bool {
        if (commentLength < valueOffset) return false;
        dst.assign((const char*)(comment + valueOffset), std::min((uint32_t)127, commentLength - valueOffset));
        return true;
    };

    auto storePictureSegment = [&](uint64_t filePos, uint32_t length) {
        if (length == 0) return;
        m_flacBlockPicItem.push_back(filePos);
        m_flacBlockPicItem.push_back(length);
    };

    enum { streamInfo, padding, application, seekTable, vorbisComment, cueSheet, picture };

    // Continue reading a PICTURE metadata block
    if (m_flacRemainPictureBlock > 0) {
        const uint32_t take = std::min((uint32_t)nBytes, (uint32_t)m_flacRemainPictureBlock);
        storePictureSegment(m_flacCurrentFilePos, take);
        m_flacRemainPictureBlock -= take;
        return FLAC_PARSE_OGG_DONE;
    }

    mdBlockHeader = *(inbuf + pos);
    m_f_lastMetaDataBlock = mdBlockHeader & 0b10000000; // FLAC_LOG_INFO("lastMdBlockFlag {}", m_f_lastMetaDataBlock);
    blockType = mdBlockHeader & 0b01111111;             // FLAC_LOG_INFO("blockType {}", blockType);

    blockLength = *(inbuf + pos + 1) << 16;
    blockLength += *(inbuf + pos + 2) << 8;
    blockLength += *(inbuf + pos + 3); // FLAC_LOG_INFO("blockLength {}", blockLength);
    nBytes -= 4;
    pos += 4;

    switch (blockType) {
        case streamInfo:

            minBlocksize += *(inbuf + pos + 0) << 8;
            minBlocksize += *(inbuf + pos + 1);
            maxBlocksize += *(inbuf + pos + 2) << 8;
            maxBlocksize += *(inbuf + pos + 3);
            // FLAC_LOG_INFO("minBlocksize {}", minBlocksize);
            // FLAC_LOG_INFO("maxBlocksize {}", maxBlocksize);
            FLACMetadataBlock->minblocksize = minBlocksize;
            FLACMetadataBlock->maxblocksize = maxBlocksize;

            if (maxBlocksize > m_maxBlocksize) {
                FLAC_LOG_ERROR("s_blocksize is too big: {} bytes, max block size: {}", maxBlocksize, m_maxBlocksize);
                return FLAC_ERR;
            }

            minFrameSize = *(inbuf + pos + 4) << 16;
            minFrameSize += *(inbuf + pos + 5) << 8;
            minFrameSize += *(inbuf + pos + 6);
            maxFrameSize = *(inbuf + pos + 7) << 16;
            maxFrameSize += *(inbuf + pos + 8) << 8;
            maxFrameSize += *(inbuf + pos + 9);
            // FLAC_LOG_INFO("minFrameSize {}", minFrameSize);
            // FLAC_LOG_INFO("maxFrameSize {}", maxFrameSize);
            FLACMetadataBlock->minframesize = minFrameSize;
            FLACMetadataBlock->maxframesize = maxFrameSize;

            sampleRate = *(inbuf + pos + 10) << 12;
            sampleRate += *(inbuf + pos + 11) << 4;
            sampleRate += (*(inbuf + pos + 12) & 0xF0) >> 4;
            // FLAC_LOG_INFO("sampleRate {}", sampleRate);
            FLACMetadataBlock->sampleRate = sampleRate;
            nrOfChannels = ((*(inbuf + pos + 12) & 0x0E) >> 1) + 1;
            // FLAC_LOG_INFO("nrOfChannels {}", nrOfChannels);
            FLACMetadataBlock->numChannels = nrOfChannels;
            bitsPerSample = (*(inbuf + pos + 12) & 0x01) << 4;
            bitsPerSample += ((*(inbuf + pos + 13) & 0xF0) >> 4) + 1;
            FLACMetadataBlock->bitsPerSample = bitsPerSample;
            // FLAC_LOG_INFO("bitsPerSample {}", bitsPerSample);
            totalSamplesInStream = (uint64_t)(*(inbuf + pos + 13) & 0x0F) << 32;
            totalSamplesInStream += (uint64_t)(*(inbuf + pos + 14)) << 24;
            totalSamplesInStream += (uint64_t)(*(inbuf + pos + 15)) << 16;
            totalSamplesInStream += (uint64_t)(*(inbuf + pos + 16)) << 8;
            totalSamplesInStream += (uint64_t)(*(inbuf + pos + 17));
            // FLAC_LOG_INFO("totalSamplesInStream {}", totalSamplesInStream);
            FLACMetadataBlock->totalSamples = totalSamplesInStream;

            // FLAC_LOG_INFO("nBytes {}, blockLength {}", nBytes, blockLength);

            if (blockLength != 34 || nBytes < 34) {
                FLAC_LOG_ERROR("Invalid STREAMINFO block length: {}", blockLength);
                return FLAC_ERR;
            }

            pos += blockLength;
            nBytes -= blockLength;
            return ret;

        case padding: { // PADDING
            if (blockLength > (uint32_t)nBytes) {
                FLAC_LOG_ERROR("Flac invalid PADDING block length: {}", blockLength);
                return FLAC_ERR;
            }
            // Skip complete padding block
            pos += blockLength;
            nBytes -= blockLength;
            return FLAC_PARSE_OGG_DONE;
        }

        case vorbisComment: { // https://www.xiph.org/vorbis/doc/v-comment.html

            const uint32_t vorbisBlockEnd = (uint32_t)pos + (uint32_t)blockLength;
            vendorLength = readLE32(inbuf + pos);
            if (vendorLength > FLAC_MAX_VORBIS_VENDOR_LENGTH) {
                FLAC_LOG_ERROR("Flac Vorbis vendor string too long: {} bytes, max: {}", vendorLength, FLAC_MAX_VORBIS_VENDOR_LENGTH);
                return FLAC_ERR;
            }
            if (vendorLength > (uint32_t)blockLength - 8) {
                FLAC_LOG_ERROR("Flac invalid Vorbis vendor string length: {}, block length: {}", vendorLength, blockLength);
                return FLAC_ERR;
            }

            if (!m_flacVendorString.alloc(vendorLength + 1, "m_flacVendorString")) {
                m_valid = false;
                return FLAC_ERR;
            }
            m_flacVendorString.clear();
            m_flacVendorString.copy_from((char*)inbuf + pos + 4, vendorLength);
            // FLAC_LOG_VERBOSE("Vendor: {}", m_flacVendorString.c_get());

            pos += 4 + vendorLength;
            userCommentListLength = readLE32(inbuf + pos);

            pos += 4;
            commemtStringLength = 0;
            for (uint32_t i = 0; i < userCommentListLength; i++) {
                if ((uint32_t)pos + 4 > vorbisBlockEnd) {
                    FLAC_LOG_ERROR("Flac invalid Vorbis comment list length: {}", userCommentListLength);
                    return FLAC_ERR;
                }

                commemtStringLength = readLE32(inbuf + pos);
                if (commemtStringLength > FLAC_MAX_VORBIS_COMMENT_ENTRY_LENGTH) {
                    FLAC_LOG_ERROR("Flac Vorbis comment string too long: {} bytes, max: {}", commemtStringLength, FLAC_MAX_VORBIS_COMMENT_ENTRY_LENGTH);
                    return FLAC_ERR;
                }
                if (commemtStringLength > vorbisBlockEnd - ((uint32_t)pos + 4)) {
                    FLAC_LOG_ERROR("Flac invalid Vorbis comment string length: {}", commemtStringLength);
                    return FLAC_ERR;
                }

                const uint8_t* comment = inbuf + pos + 4;

                if (isVorbisField(comment, commemtStringLength, "TITLE", "title", 6)) {
                    assignVorbisValue(vb[0], comment, commemtStringLength, 6);
                    audio.info(audio, Audio::evt_id3data, "Title: {}", vb[0].c_get());
                    // FLAC_LOG_VERBOSE("TITLE: {}", vb[0].c_get());
                }
                if (isVorbisField(comment, commemtStringLength, "ARTIST", "artist", 7)) {
                    assignVorbisValue(vb[1], comment, commemtStringLength, 7);
                    audio.info(audio, Audio::evt_id3data, "Artist: {}", vb[1].c_get());
                    // FLAC_LOG_VERBOSE("ARTIST: {}", vb[1].c_get());
                }
                if (isVorbisField(comment, commemtStringLength, "GENRE", "genre", 6)) {
                    assignVorbisValue(vb[2], comment, commemtStringLength, 6);
                    audio.info(audio, Audio::evt_id3data, "Genre: {}", vb[2].c_get());
                    FLAC_LOG_VERBOSE("GENRE: {}", vb[2].c_get());
                }
                if (isVorbisField(comment, commemtStringLength, "ALBUM", "album", 6)) {
                    assignVorbisValue(vb[3], comment, commemtStringLength, 6);
                    audio.info(audio, Audio::evt_id3data, "Album: {}", vb[3].c_get());
                    FLAC_LOG_VERBOSE("ALBUM: {}", vb[3].c_get());
                }
                if (isVorbisField(comment, commemtStringLength, "COMMENT", "comment", 8)) {
                    assignVorbisValue(vb[4], comment, commemtStringLength, 8);
                    audio.info(audio, Audio::evt_id3data, "Comments: {}", vb[4].c_get());
                    FLAC_LOG_VERBOSE("COMMENT: {}", vb[4].c_get());
                }
                if (isVorbisField(comment, commemtStringLength, "DATE", "date", 5)) {
                    assignVorbisValue(vb[5], comment, commemtStringLength, 5);
                    audio.info(audio, Audio::evt_id3data, "Date: {}", vb[5].c_get());
                    FLAC_LOG_VERBOSE("DATE: {}", vb[5].c_get());
                }
                if (isVorbisField(comment, commemtStringLength, "TRACKNUMBER", "tracknumber", 12)) {
                    assignVorbisValue(vb[6], comment, commemtStringLength, 12);
                    audio.info(audio, Audio::evt_id3data, "Track number/Position in set: {}", vb[6].c_get());
                    FLAC_LOG_VERBOSE("TRACKNUMBER: {}", vb[6].c_get());
                }
                if (isVorbisField(comment, commemtStringLength, "METADATA_BLOCK_PICTURE", "metadata_block_picture", 23)) {
                    if (commemtStringLength < 23) {
                        FLAC_LOG_ERROR("Flac invalid METADATA_BLOCK_PICTURE length: {}", commemtStringLength);
                        return FLAC_ERR;
                    }
                    FLAC_LOG_VERBOSE("METADATA_BLOCK_PICTURE found, commemtStringLength {}", commemtStringLength);
                    m_flacBlockPicLen = commemtStringLength - 23;
                    m_flacBlockPicPos = m_flacCurrentFilePos + pos + 4 + 23;
                    m_flacBlockPicLenUntilFrameEnd = 0;
                    if ((uint32_t)nBytes > (uint32_t)pos + 23) m_flacBlockPicLenUntilFrameEnd = (uint32_t)nBytes - ((uint32_t)pos + 23);
                    if (m_flacBlockPicLen < m_flacBlockPicLenUntilFrameEnd) m_flacBlockPicLenUntilFrameEnd = m_flacBlockPicLen;
                    m_flacRemainBlockPicLen = m_flacBlockPicLen - m_flacBlockPicLenUntilFrameEnd;
                    // FLAC_LOG_INFO("s_flacBlockPicPos {}, m_flacBlockPicLen {}", m_flacBlockPicPos, m_flacBlockPicLen);
                    // FLAC_LOG_INFO("s_flacBlockPicLenUntilFrameEnd {}, m_flacRemainBlockPicLen {}", m_flacBlockPicLenUntilFrameEnd, m_flacRemainBlockPicLen);
                    if (m_flacRemainBlockPicLen <= 0) m_f_lastMetaDataBlock = true; // exeption:: goto audiopage after commemt if lastMetaDataFlag is not set
                    if (m_flacBlockPicLen) {
                        m_flacBlockPicItem.push_back(m_flacBlockPicPos);
                        m_flacBlockPicItem.push_back(m_flacBlockPicLenUntilFrameEnd);
                    }
                }
                pos += 4 + commemtStringLength;
                FLAC_LOG_VERBOSE("nBytes {}, pos {}, commemtStringLength {}", nBytes, pos, commemtStringLength);
            }
            if (vb[1].valid() && vb[0].valid()) { // artist and title
                m_flacStreamTitle.assign(vb[1].c_get());
                m_flacStreamTitle.append(" - ");
                m_flacStreamTitle.append(vb[0].c_get());
                m_f_flacNewStreamtitle = true;
            } else if (vb[1].valid()) {
                m_flacStreamTitle.assign(vb[1].c_get());
                m_f_flacNewStreamtitle = true;
            } else if (vb[0].valid()) {
                m_flacStreamTitle.assign(vb[0].c_get());
                m_f_flacNewStreamtitle = true;
            }
            return ret;
        }

        case picture: {
            m_flacBlockPicLen = blockLength;
            const uint32_t take = std::min((uint32_t)nBytes, (uint32_t)blockLength);
            // Position immediately after the 4-byte metadata header
            storePictureSegment(m_flacCurrentFilePos + pos, take);
            m_flacRemainPictureBlock = blockLength - take;
            return FLAC_PARSE_OGG_DONE;
        }
        case application:
        case seekTable:
        case cueSheet: {
            if (blockLength > nBytes) {
                FLAC_LOG_ERROR("Metadata block {} too large: {} bytes available, {} required", blockType, nBytes, blockLength);
                return FLAC_ERR;
            }

            pos += blockLength;
            nBytes -= blockLength;

            // OGG-FLAC: Ein Metadatenblock pro OGG-Paket.
            return FLAC_PARSE_OGG_DONE;
        }
        default: {
            if (blockLength > (uint32_t)nBytes) {
                FLAC_LOG_ERROR("Invalid metadata block type {}, length {}", blockType, blockLength);
                return FLAC_ERR;
            }

            pos += blockLength;
            nBytes -= blockLength;
            return FLAC_PARSE_OGG_DONE;
        }
    }
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int32_t FlacDecoder::decode(uint8_t* inbuf, int32_t* bytesLeft, int32_t* outbuf) { //  MAIN LOOP

    int32_t ret = 0;

    if (m_f_flacFirstCall) { // determine if ogg or flag
        m_f_flacFirstCall = false;
        m_nBytes = 0;
        if (FLAC_specialIndexOf(inbuf, "OggS", 5) == 0) {
            m_isOGG = true;
            m_flacPageNr = FLAC_IDENTIFICATION_HEADER;
            m_f_first_flac_frame = true;
        }
    }

    if (!m_isOGG) {
        ret = decodeNative(inbuf, bytesLeft, outbuf);
    } else {
        ret = decodeOgg(inbuf, bytesLeft, outbuf);
    }
    if (ret == FLAC_STOP) FLAC_LOG_ERROR("stop");
    return ret;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int32_t FlacDecoder::decodeContinuedBuffer(int32_t* outbuf) {

    const int32_t available = m_continued.remaining;
    int32_t       remaining = available;

    const int32_t ret = decodeNative(m_continued.buffer.get() + m_continued.readOffset, &remaining, outbuf);

    const int32_t consumed = available - remaining;

    m_flacCurrentFilePos += consumed;

    m_continued.remaining -= consumed;
    m_continued.readOffset += consumed;

    if (m_continued.remaining < 0) { m_continued.remaining = 0; }

    FLAC_LOG_INFO("filled {}, consumed {}", m_continued.remaining, consumed);

    return ret;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int32_t FlacDecoder::decodePendingSegment(uint8_t* inbuf, int32_t* bytesLeft, int32_t* outbuf) {

    const int32_t remaining = m_nBytes;

    if (m_flacAudioDataStart == 0) { m_flacAudioDataStart = m_flacCurrentFilePos; }

    const int32_t ret = decodeNative(inbuf, &m_nBytes, outbuf);
    const int32_t consumed = remaining - m_nBytes;

    m_flacCurrentFilePos += consumed;
    *bytesLeft -= consumed;

    // FLAC frame extends beyond the current OGG segment.
    if (m_nBytes < 0) { m_nBytes = 0; }

    return ret;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int32_t FlacDecoder::appendContinuedOggSegment(uint8_t* inbuf, int32_t* bytesLeft, uint32_t segmentLength) {
    m_continued.waitingForContinuation = false;
    if (m_continued.remaining + segmentLength > UINT16_MAX + 1) {
        FLAC_LOG_ERROR("Continued packet exceeds buffer size");
        m_continued.remaining = 0;
        return FLAC_ERR;
    }
    memcpy(m_continued.buffer.get() + m_continued.remaining, inbuf, segmentLength);
    *bytesLeft -= segmentLength;
    m_continued.remaining += segmentLength;

    FLAC_LOG_INFO("buffer filled 2 {}", m_continued.remaining);
    m_continued.readOffset = 0;
    return FLAC_CONTINUE;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int32_t FlacDecoder::startContinuedOggSegment(uint8_t* inbuf, int32_t* bytesLeft, uint32_t segmentLength) {
    memcpy(m_continued.buffer.get(), inbuf, segmentLength);
    m_continued.remaining = segmentLength;
    *bytesLeft -= segmentLength;
    m_continued.waitingForContinuation = true;
    FLAC_LOG_INFO("buffer filled 1 {}", m_continued.remaining);
    return FLAC_CONTINUE;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int32_t FlacDecoder::decodeOgg(uint8_t* inbuf, int32_t* bytesLeft, int32_t* outbuf) {

    int32_t ret = FLAC_NONE;

    // 1. Process pending FLAC audio data
    if (!m_continued.waitingForContinuation && m_continued.remaining > 0) { return decodeContinuedBuffer(outbuf); } // audio segment with OggS in between
    if (m_nBytes > 0) { return decodePendingSegment(inbuf, bytesLeft, outbuf); }                                    // regular audio

    if (m_nBytes < 0) {
        FLAC_LOG_ERROR("Flac decoder asynchronous");
        return FLAC_ERR;
    }

    // 2. Check end of OGG stream
    if (m_f_oggLastPage && m_ogg_items.segment_table.empty()) {
        if (FLAC_specialIndexOf(inbuf, "OggS", 5) == 0) {
            m_flacPageNr = 0;
        } else {
            return FLAC_END;
        }
    }

    // 3. Get next OGG page if necessary
    if (m_ogg_items.segment_table.empty()) { return parseOGG(inbuf, bytesLeft); }

    // 4. Get next OGG segment
    m_segmLength = m_ogg_items.segment_table.front();
    m_ogg_items.segment_table.pop_front();

    // 5. Handle continued OGG packets
    if (m_continued.waitingForContinuation && m_f_oggContinuedPage) { return appendContinuedOggSegment(inbuf, bytesLeft, m_segmLength); }
    if (m_flacPageNr == FLAC_DECODE && m_ogg_items.segment_table.empty() && m_f_oggContinuedPacket) { //
        return startContinuedOggSegment(inbuf, bytesLeft, m_segmLength);
    }

    // 6. Check for pending cover picture
    if (m_flacRemainBlockPicLen <= 0 && !m_f_flacNewMetadataBlockPicture && !m_flacBlockPicItem.empty()) { m_f_flacNewMetadataBlockPicture = true; }

    // 7. Process current FLAC packet
    switch (m_flacPageNr) {
        case FLAC_IDENTIFICATION_HEADER: {
            ret = parseFlacFirstPacket(inbuf, m_segmLength);
            if (ret == FLAC_OGG_PAGEHEADER) { // Page header found, identification header follows
                *bytesLeft -= m_segmLength;
                m_flacCurrentFilePos += m_segmLength;
                return FLAC_PARSE_OGG_DONE;
            }

            if (ret == m_segmLength) {
                m_flacPageNr = FLAC_METADATA_BLOCK_HEADER;
                break;
            }

            if (ret < 0) { break; }

            if (ret < m_segmLength) {
                m_segmLength -= ret;
                *bytesLeft -= ret;
                m_flacCurrentFilePos += ret;
                inbuf += ret;

                m_flacPageNr = FLAC_METADATA_BLOCK_HEADER;
            }

            [[fallthrough]];
        }

        case FLAC_METADATA_BLOCK_HEADER: {
            if (m_flacRemainBlockPicLen > 0) {
                m_flacRemainBlockPicLen -= m_segmLength;
                m_flacBlockPicItem.push_back(m_flacCurrentFilePos);
                m_flacBlockPicItem.push_back(m_segmLength);
                if (m_flacRemainBlockPicLen <= 0 && m_flacRemainPictureBlock == 0) { m_flacPageNr = FLAC_DECODE; }
                ret = FLAC_PARSE_OGG_DONE;
                break;
            }
            ret = parseMetaDataBlockHeader(inbuf, m_segmLength);
            if (m_f_lastMetaDataBlock && m_flacRemainBlockPicLen <= 0 && m_flacRemainPictureBlock == 0) { m_flacPageNr = FLAC_DECODE; }
            break;
        }

        case FLAC_DECODE: {
            m_nBytes = m_segmLength;
            return FLAC_PARSE_OGG_DONE;
        }
    }

    // 8. Update input position
    *bytesLeft -= m_segmLength;
    m_flacCurrentFilePos += m_segmLength;

    return ret;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
bool FlacDecoder::isAudioDecoding() {
    return m_f_isisAudioDecoding;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int8_t FlacDecoder::decodeNative(uint8_t* inbuf, int32_t* bytesLeft, int32_t* outbuf) {

    m_f_isisAudioDecoding = true;
    int32_t        bl = *bytesLeft;
    static int32_t sbl = 0;

    if (m_flacStatus != OUT_SAMPLES) {
        m_rIndex = 0;
        m_flacInptr = inbuf;
    }

    while (m_flacStatus == DECODE_FRAME) { // Read a ton of header fields, and ignore most of them
        int32_t ret = decodeFrame(inbuf, bytesLeft);
        if (ret != 0) return ret;
        if (*bytesLeft < FLAC_MAX_BLOCKSIZE) return FLAC_DECODE_FRAMES_LOOP; // need more data
        sbl += bl - *bytesLeft;
    }

    if (m_flacStatus == DECODE_SUBFRAMES) {
        // Decode each channel's subframe, then skip footer
        int32_t ret = decodeSubframes(bytesLeft);
        if (ret != 0) return ret;
        m_flacStatus = OUT_SAMPLES;
        sbl += bl - *bytesLeft;
    }

    if (m_flacStatus == OUT_SAMPLES) { // Write the decoded samples
        // blocksize can be much greater than outbuff, so we can't stuff all in once
        // therefore we need often more than one loop (split outputblock into pieces)
        uint32_t blockSize;
        if (m_numOfOutSamples - m_offset > m_outBuffSize / 2) {
            blockSize = m_outBuffSize / 2;
            m_flacValidSamples = m_outBuffSize / 2;
        } else {
            blockSize = m_numOfOutSamples - m_offset;
            m_flacValidSamples = blockSize;
        }

        if (FLACMetadataBlock->numChannels == 1) {
            const int64_t* src = m_samplesBuffer[0].get() + m_offset;

            for (int32_t i = 0; i < blockSize; i++) {
                int32_t val = *src++;
                if (FLACMetadataBlock->bitsPerSample == 8) {
                    val += 128;
                    outbuf[i * 2] = (val << 24);
                    outbuf[i * 2 + 1] = (val << 24);
                } else if (FLACMetadataBlock->bitsPerSample == 16) {
                    outbuf[i * 2] = (val << 16);
                    outbuf[i * 2 + 1] = (val << 16);
                } else if (FLACMetadataBlock->bitsPerSample == 24) {
                    outbuf[i * 2] = (val << 8);
                    outbuf[i * 2 + 1] = (val << 8);
                } else if (FLACMetadataBlock->bitsPerSample == 32) {
                    outbuf[i * 2] = (val);
                    outbuf[i * 2 + 1] = (val);
                }
                if (i * 2 + 1 > m_outBuffSize) FLAC_LOG_ERROR("output buffer word capacity > outBuffSize");
            }
        }

        if (FLACMetadataBlock->numChannels == 2) {
            const int64_t* left = m_samplesBuffer[0].get() + m_offset;
            const int64_t* right = m_samplesBuffer[1].get() + m_offset;

            for (int32_t i = 0; i < blockSize; i++) {
                int32_t l = *left++;
                int32_t r = *right++;
                if (FLACMetadataBlock->bitsPerSample == 8) {
                    l += 128;
                    r += 128;
                    outbuf[i * 2] = (l << 24);
                    outbuf[i * 2 + 1] = (r << 24);
                } else if (FLACMetadataBlock->bitsPerSample == 16) {
                    outbuf[i * 2] = l = (l << 16);
                    outbuf[i * 2 + 1] = (r << 16);
                } else if (FLACMetadataBlock->bitsPerSample == 24) {
                    outbuf[i * 2] = (l << 8);
                    outbuf[i * 2 + 1] = (r << 8);
                } else if (FLACMetadataBlock->bitsPerSample == 32) {
                    outbuf[i * 2] = l;
                    outbuf[i * 2 + 1] = r;
                }
                if (i * 2 + 1 > m_outBuffSize) FLAC_LOG_ERROR("output buffer word capacity > outBuffSize");
            }
        }

        m_offset += blockSize;
        if (sbl > 0) {
            m_flacCompressionRatio = (float)((m_flacValidSamples * 2) * FLACMetadataBlock->numChannels) / sbl; // valid samples are 16 bit
            sbl = 0;
            m_flacBitrate = FLACMetadataBlock->sampleRate * FLACMetadataBlock->bitsPerSample * FLACMetadataBlock->numChannels;
            m_flacBitrate /= m_flacCompressionRatio;
            //      FLAC_LOG_INFO("s_flacBitrate {}, m_flacCompressionRatio {}, FLACMetadataBlock->sampleRate {} ", m_flacBitrate, m_flacCompressionRatio, FLACMetadataBlock->sampleRate);
        }

        if (m_offset != m_numOfOutSamples) return GIVE_NEXT_LOOP;

        m_offset = 0;
    }

    alignToByte();
    readUint(16, bytesLeft);
    //    m_flacCompressionRatio = (float)m_bytesDecoded / (float)s_numOfOutSamples * FLACMetadataBlock->numChannels * (16/8);
    //    FLAC_LOG_INFO("s_flacCompressionRatio {}", m_flacCompressionRatio);
    m_flacStatus = DECODE_FRAME;
    return FLAC_NONE;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int8_t FlacDecoder::decodeFrame(uint8_t* inbuf, int32_t* bytesLeft) {

    if (FLAC_specialIndexOf(inbuf, "OggS", *bytesLeft) == 0) { // async? => new sync is OggS => reset and decode (not page 0 or 1)
        decoderReset();
        return FLAC_OGG_SYNC_FOUND;
    }
    if (inbuf[0] != 0xFF || inbuf[1] != 0xF8) {
        if (m_f_first_flac_frame && m_f_oggContinuedPage) { // these are the remains of a previous FLAC frame that was interrupted by OGG. We continue with the next segment,
            // FLAC_LOG_WARN("need next segment");
            m_f_first_flac_frame = false;
            *bytesLeft -= m_segmLength;
            return FLAC_NONE;
        }
        FLAC_LOG_ERROR("Sync 0xFFF8 not found");
        return FLAC_ERR;
    }

    m_rIndex = 0;
    m_flac_bitBuffer = 0;
    coefs.clear();

    readUint(14 + 1, bytesLeft); // synccode + reserved bit
    FLACFrameHeader->blockingStrategy = readUint(1, bytesLeft);
    FLACFrameHeader->blockSizeCode = readUint(4, bytesLeft);
    FLACFrameHeader->sampleRateCode = readUint(4, bytesLeft);
    FLACFrameHeader->chanAsgn = readUint(4, bytesLeft);
    FLACFrameHeader->sampleSizeCode = readUint(3, bytesLeft);
    if (!FLACMetadataBlock->numChannels) {
        if (FLACFrameHeader->chanAsgn == 0) FLACMetadataBlock->numChannels = 1;
        if (FLACFrameHeader->chanAsgn == 1) FLACMetadataBlock->numChannels = 2;
        if (FLACFrameHeader->chanAsgn > 7) FLACMetadataBlock->numChannels = 2;
    }

    if (FLACMetadataBlock->numChannels < 1) {
        FLAC_LOG_ERROR("Flac unknown channel assignment, ch: {}", FLACMetadataBlock->numChannels);
        return FLAC_STOP;
    }
    if (FLACMetadataBlock->numChannels > FLAC_MAX_CHANNELS) {
        FLAC_LOG_ERROR("Flac unsupported channel count: {}, max: {}, at pos {}", FLACMetadataBlock->numChannels, FLAC_MAX_CHANNELS, m_flacCurrentFilePos);
        return FLAC_STOP;
    }
    if (FLACFrameHeader->chanAsgn <= 7) {
        uint8_t frameChannels = FLACFrameHeader->chanAsgn + 1;
        if (frameChannels != FLACMetadataBlock->numChannels) {
            FLAC_LOG_ERROR("Flac channel assignment mismatch, assignment: {}, channels: {}", FLACFrameHeader->chanAsgn, FLACMetadataBlock->numChannels);
            return FLAC_ERR;
        }
    } else if (FLACFrameHeader->chanAsgn <= 10) {
        if (FLACMetadataBlock->numChannels != 2) {
            FLAC_LOG_ERROR("Flac stereo channel assignment requires 2 channels, assignment: {}, channels: {}", FLACFrameHeader->chanAsgn, FLACMetadataBlock->numChannels);
            return FLAC_ERR;
        }
    } else {
        FLAC_LOG_ERROR("Flac reserved channel assignment, {}", FLACFrameHeader->chanAsgn);
        return FLAC_ERR;
    }
    if (!FLACMetadataBlock->bitsPerSample) {
        if (FLACFrameHeader->sampleSizeCode == 1) FLACMetadataBlock->bitsPerSample = 8;
        if (FLACFrameHeader->sampleSizeCode == 2) FLACMetadataBlock->bitsPerSample = 12;
        if (FLACFrameHeader->sampleSizeCode == 4) FLACMetadataBlock->bitsPerSample = 16;
        if (FLACFrameHeader->sampleSizeCode == 5) FLACMetadataBlock->bitsPerSample = 20;
        if (FLACFrameHeader->sampleSizeCode == 6) FLACMetadataBlock->bitsPerSample = 24;
    }
    if (FLACMetadataBlock->bitsPerSample == 12 || FLACMetadataBlock->bitsPerSample == 20) {
        FLAC_LOG_ERROR("Flac, bits per sample must be 8, 16 or 24, is: {}", FLACMetadataBlock->bitsPerSample);
        return FLAC_STOP;
    }
    if (FLACMetadataBlock->bitsPerSample < 8) {
        FLAC_LOG_ERROR("Flac, bits per sample <8, bps: {}", FLACMetadataBlock->bitsPerSample);
        return FLAC_STOP;
    }
    if (!FLACMetadataBlock->sampleRate) {
        if (FLACFrameHeader->sampleRateCode == 1) FLACMetadataBlock->sampleRate = 88200;
        if (FLACFrameHeader->sampleRateCode == 2) FLACMetadataBlock->sampleRate = 176400;
        if (FLACFrameHeader->sampleRateCode == 3) FLACMetadataBlock->sampleRate = 192000;
        if (FLACFrameHeader->sampleRateCode == 4) FLACMetadataBlock->sampleRate = 8000;
        if (FLACFrameHeader->sampleRateCode == 5) FLACMetadataBlock->sampleRate = 16000;
        if (FLACFrameHeader->sampleRateCode == 6) FLACMetadataBlock->sampleRate = 22050;
        if (FLACFrameHeader->sampleRateCode == 7) FLACMetadataBlock->sampleRate = 24000;
        if (FLACFrameHeader->sampleRateCode == 8) FLACMetadataBlock->sampleRate = 32000;
        if (FLACFrameHeader->sampleRateCode == 9) FLACMetadataBlock->sampleRate = 44100;
        if (FLACFrameHeader->sampleRateCode == 10) FLACMetadataBlock->sampleRate = 48000;
        if (FLACFrameHeader->sampleRateCode == 11) FLACMetadataBlock->sampleRate = 96000;
    }
    readUint(1, bytesLeft);
    uint32_t temp = (readUint(8, bytesLeft) << 24);
    temp = ~temp;
    uint32_t shift = 0x80000000; // Number of leading zeros
    int8_t   count = 0;
    for (int32_t i = 0; i < 32; i++) {
        if ((temp & shift) == 0) {
            count++;
            shift >>= 1;
        } else
            break;
    }
    count--;
    for (int32_t i = 0; i < count; i++) readUint(8, bytesLeft);
    uint32_t decodedBlockSize = 0;
    if (FLACFrameHeader->blockSizeCode == 1)
        decodedBlockSize = 192;
    else if (2 <= FLACFrameHeader->blockSizeCode && FLACFrameHeader->blockSizeCode <= 5)
        decodedBlockSize = 576U << (FLACFrameHeader->blockSizeCode - 2);
    else if (FLACFrameHeader->blockSizeCode == 6)
        decodedBlockSize = readUint(8, bytesLeft) + 1;
    else if (FLACFrameHeader->blockSizeCode == 7)
        decodedBlockSize = readUint(16, bytesLeft) + 1;
    else if (8 <= FLACFrameHeader->blockSizeCode && FLACFrameHeader->blockSizeCode <= 15)
        decodedBlockSize = 256U << (FLACFrameHeader->blockSizeCode - 8);
    else {
        FLAC_LOG_ERROR("Flac, reserved blocksize unsupported, block size code: {}", FLACFrameHeader->blockSizeCode);
        return FLAC_ERR;
    }
    if (decodedBlockSize == 0 || decodedBlockSize > FLAC_MAX_BLOCKSIZE) {
        FLAC_LOG_ERROR("Flac block size too large: {} samples, max: {}", decodedBlockSize, FLAC_MAX_BLOCKSIZE);
        return FLAC_ERR;
    }
    m_numOfOutSamples = decodedBlockSize;

    if (FLACFrameHeader->sampleRateCode == 12)
        readUint(8, bytesLeft);
    else if (FLACFrameHeader->sampleRateCode == 13 || FLACFrameHeader->sampleRateCode == 14) { readUint(16, bytesLeft); }
    readUint(8, bytesLeft);

    const uint8_t neededChannels = (FLACMetadataBlock->numChannels == 2) ? 2 : 1;
    for (int32_t i = 0; i < neededChannels; i++) {
        if (m_samplesBuffer[i].size() == m_numOfOutSamples) continue;
        if (!m_samplesBuffer[i].calloc_array(m_numOfOutSamples, "m_samplesBuffer") || !m_samplesBuffer[i].valid()) {
            FLAC_LOG_ERROR("not enough memory to allocate flacdecoder buffer {}, samples: {}", i, m_numOfOutSamples);
            m_samplesBuffer[i].reset();
            m_valid = false;
            return FLAC_ERR;
        }
    }

    for (int32_t i = neededChannels; i < FLAC_MAX_CHANNELS; i++) {
        if (m_samplesBuffer[i].valid()) { m_samplesBuffer[i].reset(); }
    }

    m_flacStatus = DECODE_SUBFRAMES;
    return FLAC_NONE;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
uint32_t FlacDecoder::getOutputSamples() {
    if (!FLACMetadataBlock->numChannels) return 0;
    return m_flacValidSamples;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
uint64_t FlacDecoder::getTotoalSamplesInStream() {
    if (!FLACMetadataBlock) return 0;
    return FLACMetadataBlock->totalSamples;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
uint8_t FlacDecoder::getBitsPerSample() {
    if (!FLACMetadataBlock) return 0;
    return FLACMetadataBlock->bitsPerSample;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
uint8_t FlacDecoder::getChannels() {
    if (!FLACMetadataBlock) return 0;
    return FLACMetadataBlock->numChannels;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
uint32_t FlacDecoder::getSampleRate() {
    if (!FLACMetadataBlock) return 0;
    return FLACMetadataBlock->sampleRate;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
uint32_t FlacDecoder::getBitRate() {
    return m_flacBitrate;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
uint32_t FlacDecoder::getAudioDataStart() {
    return m_flacAudioDataStart;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
uint32_t FlacDecoder::getAudioFileDuration() {
    if (getSampleRate()) {                                           // DIV0
        uint32_t afd = getTotoalSamplesInStream() / getSampleRate(); // AudioFileDuration
        return afd;
    }
    return 0;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int32_t FlacDecoder::val1() {
    return 0;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int32_t FlacDecoder::val2() {
    return 0;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int8_t FlacDecoder::decodeSubframes(int32_t* bytesLeft) {

    if (FLACFrameHeader->chanAsgn <= 7) {
        for (int32_t ch = 0; ch < FLACMetadataBlock->numChannels; ch++) decodeSubframe(FLACMetadataBlock->bitsPerSample, ch, bytesLeft);
    } else if (8 <= FLACFrameHeader->chanAsgn && FLACFrameHeader->chanAsgn <= 10) {
        if (FLACMetadataBlock->numChannels != 2) {
            FLAC_LOG_ERROR("Flac stereo channel assignment requires 2 channels, assignment: {}, channels: {}", FLACFrameHeader->chanAsgn, FLACMetadataBlock->numChannels);
            return FLAC_ERR;
        }
        decodeSubframe(FLACMetadataBlock->bitsPerSample + (FLACFrameHeader->chanAsgn == 9 ? 1 : 0), 0, bytesLeft);
        decodeSubframe(FLACMetadataBlock->bitsPerSample + (FLACFrameHeader->chanAsgn == 9 ? 0 : 1), 1, bytesLeft);

        int64_t*      ch0 = m_samplesBuffer[0].get();
        int64_t*      ch1 = m_samplesBuffer[1].get();
        const int32_t n = m_numOfOutSamples;

        switch (FLACFrameHeader->chanAsgn) { // 8, 9 or 10
            case 8:                          // left + side → right
                for (int32_t i = 0; i < n; i++) ch1[i] = ch0[i] - ch1[i];
                break;

            case 9: // right + side → left
                for (int32_t i = 0; i < n; i++) ch0[i] += ch1[i];
                break;

            case 10: // mid + side → left/right
                for (int32_t i = 0; i < n; i++) {
                    int32_t s = ch1[i];
                    int32_t r = ch0[i] - (s >> 1);
                    ch1[i] = r;
                    ch0[i] = r + s;
                }
                break;

            default: break;
        }
    } else {
        FLAC_LOG_ERROR("Flac reserved channel assignment, {}", FLACFrameHeader->chanAsgn);
        return FLAC_ERR;
    }
    return FLAC_NONE;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int8_t FlacDecoder::decodeSubframe(uint8_t sampleDepth, uint8_t ch, int32_t* bytesLeft) {

    int8_t ret = 0;
    readUint(1, bytesLeft);                // Zero bit padding, to prevent sync-fooling string of 1s
    uint8_t type = readUint(6, bytesLeft); // Subframe type: 000000 : SUBFRAME_CONSTANT
                                           //                000001 : SUBFRAME_VERBATIM
                                           //                00001x : reserved
                                           //                0001xx : reserved
                                           //                001xxx : if(xxx <= 4) SUBFRAME_FIXED, xxx=order ; else reserved
                                           //                01xxxx : reserved
                                           //                1xxxxx : SUBFRAME_LPC, xxxxx=order-1

    int32_t shift = readUint(1, bytesLeft); // Wasted bits-per-sample' flag:
                                            // 0 : no wasted bits-per-sample in source subblock, k=0
                                            // 1 : k wasted bits-per-sample in source subblock, k-1 follows, unary coded; e.g. k=3 => 001 follows, k=7 => 0000001 follows.
    if (shift == 1) {
        while (readUint(1, bytesLeft) == 0) { shift++; }
    }
    sampleDepth -= shift;

    if (type == 0) {                                       // Constant coding
        int32_t s = readSignedInt(sampleDepth, bytesLeft); // SUBFRAME_CONSTANT
        for (int32_t i = 0; i < m_numOfOutSamples; i++) { m_samplesBuffer[ch][i] = s; }
    } else if (type == 1) {                                                                                             // Verbatim coding
        for (int32_t i = 0; i < m_numOfOutSamples; i++) m_samplesBuffer[ch][i] = readSignedInt(sampleDepth, bytesLeft); // SUBFRAME_VERBATIM
    } else if (8 <= type && type <= 12) {
        ret = decodeFixedPredictionSubframe(type - 8, sampleDepth, ch, bytesLeft); // SUBFRAME_FIXED
        if (ret) return ret;
    } else if (32 <= type && type <= 63) {
        ret = decodeLinearPredictiveCodingSubframe(type - 31, sampleDepth, ch, bytesLeft); // SUBFRAME_LPC
        if (ret) return ret;
    } else {
        FLAC_LOG_ERROR("Flac unimplemented reserved subtype: {}", type);
        return FLAC_ERR;
    }
    if (shift > 0) {
        for (int32_t i = 0; i < m_numOfOutSamples; i++) { m_samplesBuffer[ch][i] <<= shift; }
    }
    return FLAC_NONE;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int8_t FlacDecoder::decodeFixedPredictionSubframe(uint8_t predOrder, uint8_t sampleDepth, uint8_t ch, int32_t* bytesLeft) { // SUBFRAME_FIXED

    uint8_t ret = 0;
    for (uint8_t i = 0; i < predOrder; i++) m_samplesBuffer[ch][i] = readSignedInt(sampleDepth, bytesLeft); // Unencoded warm-up samples (n = frame's bits-per-sample * predictor order).
    ret = decodeResiduals(predOrder, ch, bytesLeft);
    if (ret) return ret;
    coefs.clear();
    coefs.shrink_to_fit();
    if (predOrder == 0) coefs.resize(0);
    if (predOrder == 1) coefs.push_back(1); // FIXED_PREDICTION_COEFFICIENTS
    if (predOrder == 2) {
        coefs.push_back(2);
        coefs.push_back(-1);
    }
    if (predOrder == 3) {
        coefs.push_back(3);
        coefs.push_back(-3);
        coefs.push_back(1);
    }
    if (predOrder == 4) {
        coefs.push_back(4);
        coefs.push_back(-6);
        coefs.push_back(4);
        coefs.push_back(-1);
    }
    if (predOrder > 4) {
        FLAC_LOG_ERROR("Flac preorder too big: {}", predOrder);
        return FLAC_ERR;
    } // Error: preorder > 4"
    //    restoreLinearPrediction(ch, 0);
    restoreLinearPrediction(ch, 0, sampleDepth);
    return FLAC_NONE;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int8_t FlacDecoder::decodeLinearPredictiveCodingSubframe(int32_t lpcOrder, int32_t sampleDepth, uint8_t ch, int32_t* bytesLeft) {
    int8_t ret = 0;
    for (int32_t i = 0; i < lpcOrder; i++) {
        m_samplesBuffer[ch][i] = readSignedInt(sampleDepth, bytesLeft); // Unencoded warm-up samples (n = frame's bits-per-sample * lpc order).
    }
    int32_t precision = readUint(4, bytesLeft) + 1; // (Quantized linear predictor coefficients' precision in bits)-1 (1111 = invalid).
    int32_t shift = readSignedInt(5, bytesLeft);    // Quantized linear predictor coefficient shift needed in bits (NOTE: this number is signed two's-complement).
    coefs.clear();
    for (uint8_t i = 0; i < lpcOrder; i++) {
        coefs.push_back(readSignedInt(precision, bytesLeft)); // Unencoded predictor coefficients (n = qlp coeff precision * lpc order) (NOTE: the coefficients are signed two's-complement).
    }
    ret = decodeResiduals(lpcOrder, ch, bytesLeft);
    if (ret) return ret;
    restoreLinearPrediction(ch, shift, sampleDepth);
    return FLAC_NONE;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int8_t FlacDecoder::decodeResiduals(uint8_t warmup, uint8_t ch, int32_t* bytesLeft) {
    int32_t method = readUint(2, bytesLeft);
    if (method >= 2) {
        FLAC_LOG_ERROR("Flac reserved residual coding, method: {}", method);
        return FLAC_ERR;
    }

    const uint8_t paramBits = (method == 0 ? 4 : 5);
    const int32_t escapeParam = (method == 0 ? 0xF : 0x1E);
    const int32_t partitionOrder = readUint(4, bytesLeft);
    const int32_t numPartitions = 1 << partitionOrder;

    if (m_numOfOutSamples % numPartitions != 0) {
        FLAC_LOG_ERROR("Flac, wrong rice partition number");
        return FLAC_ERR;
    }

    const int32_t partitionSize = m_numOfOutSamples / numPartitions;
    int64_t*      sampleBase = m_samplesBuffer[ch].get();

    for (int32_t i = 0; i < numPartitions; i++) {
        const int32_t start = i * partitionSize + ((i == 0) ? warmup : 0);
        const int32_t end = (i + 1) * partitionSize;
        int64_t*      dst = sampleBase + start;
        int64_t*      dstEnd = sampleBase + end;

        const int32_t param = readUint(paramBits, bytesLeft);

        if (param < escapeParam) {
            PROFILE_SCOPE_N(1000);
#if 0
            // Rice-coded partition
            while (dst < dstEnd) {
                if (m_f_bitReaderError) break;

                uint32_t val = 0;
                // Inline Rice unary prefix
                while (readUint(1, bytesLeft) == 0) {
                    val++;
                    if (m_f_bitReaderError) { break; }
                }

                // Append remainder bits
                val = (val << param) | readUint(param, bytesLeft);

                // Convert to signed
                int64_t signedVal = (val >> 1) ^ -(val & 1);
                *dst++ = (int32_t)signedVal;
            }

            // Rice-coded partition
            // fast path – local bit reader, unary prefix via clz
#else
            // Rice-coded partition
            // 4.0.1r: szybka sciezka - lokalny czytnik bitow, prefiks unarny przez clz (zamiast jednego wywolania readUint na bit)

            const uint32_t pmask = (1u << param) - 1u;
            while (dst < dstEnd) {
                if (m_f_bitReaderError) break;

                if (*bytesLeft >= 4) {
                    uint64_t       bb = m_flac_bitBuffer;
                    uint32_t       bl = m_flacBitBufferLen;
                    uint32_t       ri = m_rIndex;
                    int32_t        left = *bytesLeft;
                    const uint8_t* in = m_flacInptr;
                    bool           slow = false;
                    // petla po probkach, dopoki jest zapas bajtow i kod miesci sie w 32-bitowym oknie
                    while (dst < dstEnd) {
                        if (left < 4) {
                            slow = true;
                            break;
                        }
                        while (bl < 32) {
                            bb = (bb << 8) | in[ri++];
                            left--;
                            bl += 8;
                        }
                        const uint32_t w = (uint32_t)(bb >> (bl - 32));
                        if (w == 0) {
                            slow = true;
                            break;
                        }
                        const uint32_t q = (uint32_t)__builtin_clz(w);
                        const uint32_t tot = q + 1u + (uint32_t)param;
                        if (tot > 32u) {
                            slow = true;
                            break;
                        }
                        const uint32_t val = (q << param) | ((w >> (32u - tot)) & pmask);
                        bl -= tot;
                        *dst++ = (int32_t)((val >> 1) ^ (0u - (val & 1u)));
                    }
                    while (bl >= 8) {
                        bl -= 8;
                        ri--;
                        left++;
                        bb >>= 8;
                    } // zwroc nieuzyte pelne bajty (jak w oryginale w buforze zostaje < 8 bitow)
                    m_flac_bitBuffer = bb;
                    m_flacBitBufferLen = (uint8_t)bl;
                    m_rIndex = (uint16_t)ri;
                    *bytesLeft = left;
                    if (!slow || dst >= dstEnd) continue;
                }

                // wolna sciezka (koniec danych, dlugi prefiks) - oryginalny kod
                uint32_t val = 0;
                // Inline Rice unary prefix
                while (readUint(1, bytesLeft) == 0) {
                    val++;
                    if (m_f_bitReaderError) { break; }
                }

                // Append remainder bits
                val = (val << param) | readUint(param, bytesLeft);

                // Convert to signed
                int64_t signedVal = (val >> 1) ^ -(val & 1);
                *dst++ = (int32_t)signedVal;
            }
#endif
        } else {
            // Escape partition (raw signed integers)
            const int32_t numBits = readUint(5, bytesLeft);
            while (dst < dstEnd) {
                if (m_f_bitReaderError) break;

                uint32_t val = readUint(numBits, bytesLeft);
                // Sign extend
                int64_t signedVal = (int64_t)(val << (32 - numBits)) >> (32 - numBits);
                *dst++ = (int32_t)signedVal;
            }
        }
    }

    if (m_f_bitReaderError) {
        FLAC_LOG_ERROR("Flac bitreader underflow");
        return FLAC_ERR;
    }
    return FLAC_NONE;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void FlacDecoder::restoreLinearPrediction(uint8_t ch, uint8_t shift, uint8_t sampleDepth) {

    const int32_t  order = (int32_t)coefs.size();
    const int32_t* c = coefs.data();
    int64_t*       buf = m_samplesBuffer[ch].get();
    if (!buf || order <= 0) return;

    // The 64-bit accumulator is only needed if the sum can exceed 32 bit. |sample| < 2^(sampleDepth-1), so
    // |sum| <= sum(|coef|) * 2^(sampleDepth-1). If that fits into int32 use the much cheaper 32-bit path (Xtensa has no 64-bit multiplier).
    int64_t sumAbs = 0;
    for (int32_t j = 0; j < order; j++) { sumAbs += (c[j] < 0) ? -(int64_t)c[j] : (int64_t)c[j]; }
    const bool fits32 = (sampleDepth >= 1) && (sampleDepth <= 32) && ((sumAbs << (sampleDepth - 1)) <= (int64_t)INT32_MAX);

    if (fits32) {
        for (int32_t i = order; i < m_numOfOutSamples; i++) {
            const int64_t* p = buf + i - 1;
            uint32_t       sum = 0;
            for (int32_t j = 0; j < order; j++) { sum += (uint32_t)((int32_t)p[-j]) * (uint32_t)c[j]; }
            buf[i] += (int32_t)sum >> shift;
        }
    } else {
        for (int32_t i = order; i < m_numOfOutSamples; i++) {
            const int64_t* p = buf + i - 1;
            int64_t        sum = 0;
            for (int32_t j = 0; j < order; j++) { sum += p[-j] * c[j]; }
            buf[i] += (sum >> shift);
        }
    }
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int32_t FlacDecoder::FLAC_specialIndexOf(uint8_t* base, const char* str, int32_t baselen, bool exact) {
    if (!base || !str || baselen < 0) return -1; // seek for str in buffer or in header up to baselen, not nullterminated

    const size_t haystackLen = (size_t)baselen;
    const size_t needleLen = strlen(str);
    const size_t matchLen = needleLen + (exact ? 1U : 0U); // // exact == true: require a terminating zero byte after the match

    if (matchLen > haystackLen) return -1;
    if (matchLen == 0) return 0;

    const size_t lastStart = haystackLen - matchLen;
    for (size_t i = 0; i <= lastStart; i++) {
        size_t j = 0;
        while (j < matchLen && base[i + j] == (uint8_t)str[j]) j++;
        if (j == matchLen) return (int32_t)i;
    }
    return -1;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
const char* FlacDecoder::arg1() {
    return nullptr;
} // virtual method
const char* FlacDecoder::arg2() {
    return nullptr;
} // virtual method
