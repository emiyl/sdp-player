#include "network.h"
#include "logging.h"
#include "logging.h"

#include <libavutil/error.h>
#include <libavutil/base64.h>
#include <libavutil/channel_layout.h>
#include <libavutil/log.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#if !defined(__SWITCH__) && !defined(_WIN32)
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#endif
#ifdef __SWITCH__
#include <switch.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#endif
#include <sys/stat.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct DemuxContext {
    AVFormatContext *format;
} DemuxContext;


static const char fallback_sdp[] =
    "v=0\r\n"
    "o=- 0 0 IN IP4 127.0.0.1\r\n"
    "s=Cemu Gamepad\r\n"
    "c=IN IP4 239.255.0.1\r\n"
    "t=0\r\n"
    "m=video 5004 RTP/AVP 96\r\n"
    "a=rtpmap:96 H264/90000\r\n"
    "a=fmtp:96 packetization-mode=1\r\n"
    "a=framerate:60\r\n"
    "a=recvonly\r\n"
    "m=audio 5006 RTP/AVP 97\r\n"
    "a=rtpmap:97 opus/48000/2\r\n"
    "a=fmtp:97 useinbandfec=1\r\n"
    "a=recvonly\r\n";

typedef struct FallbackSdpReader {
    const uint8_t *data;
    size_t size;
    size_t position;
} FallbackSdpReader;

static int fallback_sdp_read(void *opaque, uint8_t *buffer, int buffer_size)
{
    FallbackSdpReader *reader = opaque;
    if (reader->position >= reader->size)
        return AVERROR_EOF;
    size_t remaining = reader->size - reader->position;
    size_t copy_size = remaining < (size_t)buffer_size
                           ? remaining
                           : (size_t)buffer_size;
    memcpy(buffer, reader->data + reader->position, copy_size);
    reader->position += copy_size;
    return (int)copy_size;
}

static int64_t fallback_sdp_seek(void *opaque, int64_t offset, int whence)
{
    FallbackSdpReader *reader = opaque;
    int64_t position;
    if (whence == SEEK_SET)
        position = offset;
    else if (whence == SEEK_CUR)
        position = (int64_t)reader->position + offset;
    else if (whence == SEEK_END)
        position = (int64_t)reader->size + offset;
    else
        return -1;
    if (position < 0)
        return -1;
    reader->position = (size_t)position;
    return position;
}

static int open_rtp_sdp_context(AVFormatContext **format,
                                AVIOContext **sdp_io,
                                void **sdp_reader,
                                const char *name,
                                const char *sdp)
{
    size_t sdp_size = strlen(sdp);
    FallbackSdpReader *reader = calloc(1, sizeof(*reader));
    uint8_t *buffer = av_malloc(sdp_size + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!reader || !buffer) {
        free(reader);
        av_free(buffer);
        return AVERROR(ENOMEM);
    }
    memcpy(buffer, sdp, sdp_size);
    memset(buffer + sdp_size, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    reader->data = buffer;
    reader->size = sdp_size;
    reader->position = 0;

    AVIOContext *io = avio_alloc_context(
        buffer,
        (int)sdp_size,
        0,
        reader,
        fallback_sdp_read,
        NULL,
        fallback_sdp_seek
    );
    if (!io) {
        free(reader);
        av_free(buffer);
        return AVERROR(ENOMEM);
    }

    AVFormatContext *context = avformat_alloc_context();
    if (!context) {
        avio_closep(&io);
        free(reader);
        return AVERROR(ENOMEM);
    }
    context->pb = io;
    context->iformat = av_find_input_format("sdp");

    int error = avformat_open_input(&context, name,
                                    context->iformat, NULL);
    if (error < 0) {
        avformat_close_input(&context);
        free(reader);
        return error;
    }

    *format = context;
    *sdp_io = io;
    *sdp_reader = reader;
    return 0;
}

static int is_default_sdp_path(const char *sdp_path)
{
#ifdef __SWITCH__
    return strcmp(sdp_path, "sdmc:/switch/sdp-player/stream.sdp") == 0;
#else
    return strcmp(sdp_path, "stream.sdp") == 0;
#endif
}

static void av_error(const char *operation, int error)
{
    char buffer[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(error, buffer, sizeof(buffer));
    fprintf(stderr, "%s: %s\n", operation, buffer);
}

static void network_parse_address(Network *network, const char *sdp_path)
{
    strncpy(network->address, "Unknown", sizeof(network->address) - 1);
    network->address[sizeof(network->address) - 1] = '\0';

    FILE *file = fopen(sdp_path, "rb");
    if (!file)
        return;

    char line[512];
    while (fgets(line, sizeof(line), file)) {
        char *connection = strstr(line, "c=IN IP4 ");
        if (!connection)
            connection = strstr(line, "c=IN IP6 ");
        if (!connection)
            continue;

        char *address = connection + 9;
        char *end = address;
        while (*end && *end != '\r' && *end != '\n' &&
               *end != ' ' && *end != '/' && *end != '\t')
            end++;
        size_t length = (size_t)(end - address);
        if (length > 0 && length < sizeof(network->address)) {
            memcpy(network->address, address, length);
            network->address[length] = '\0';
        }
        break;
    }
    fclose(file);
}

static int network_parse_media(Network *network, const char *sdp_path)
{
    char *data = NULL;
    size_t size = 0;
    char receive_address[128] = "0.0.0.0";
    FILE *file = fopen(sdp_path, "rb");
    if (file) {
        fseek(file, 0, SEEK_END);
        long file_size = ftell(file);
        rewind(file);
        if (file_size > 0) {
            data = malloc((size_t)file_size + 1);
            if (data) {
                size = fread(data, 1, (size_t)file_size, file);
                data[size] = '\0';
            }
        }
        fclose(file);
    } else if (is_default_sdp_path(sdp_path)) {
        size = sizeof(fallback_sdp) - 1;
        data = malloc(size + 1);
        if (data) {
            memcpy(data, fallback_sdp, size);
            data[size] = '\0';
        }
    }
    if (!data)
        return -1;

    network->format = avformat_alloc_context();
    if (!network->format) {
        free(data);
        return -1;
    }
    network->video_index = -1;
    network->audio_index = -1;
    char sprop_parameter_sets[2048] = {0};

    char *line = data;
    while (*line) {
        char *end = strchr(line, '\n');
        if (end)
            *end = '\0';

        if (strncmp(line, "c=IN IP4 ", 9) == 0) {
            char *address = line + 9;
            char *address_end = address;
            while (*address_end && *address_end != '\r' &&
                   *address_end != ' ' && *address_end != '/')
                address_end++;
            size_t address_size =
                (size_t)(address_end - address);
            if (address_size > 0 &&
                address_size < sizeof(receive_address)) {
                memcpy(receive_address, address, address_size);
                receive_address[address_size] = '\0';
                strncpy(network->address, receive_address,
                        sizeof(network->address) - 1);
                network->address[sizeof(network->address) - 1] = '\0';
            }
        } else if (strstr(line, "sprop-parameter-sets=")) {
            const char *sets =
                strstr(line, "sprop-parameter-sets=");
            if (sets) {
                sets += strlen("sprop-parameter-sets=");
                char *comma = strchr(sets, ',');
                if (comma)
                    comma = comma;
                strncpy(sprop_parameter_sets, sets,
                        sizeof(sprop_parameter_sets) - 1);
                sprop_parameter_sets[sizeof(sprop_parameter_sets) - 1] =
                    '\0';
                char *end = sprop_parameter_sets;
                while (*end && *end != '\r' && *end != '\n')
                    end++;
                *end = '\0';
            }
        } else if (strncmp(line, "m=video ", 8) == 0) {
            int port = 0;
            if (sscanf(line + 8, "%d", &port) == 1) {
                AVStream *stream = avformat_new_stream(network->format, NULL);
                if (stream) {
                    stream->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
                    stream->codecpar->codec_id = AV_CODEC_ID_H264;
                    network->video_index = (int)stream->index;
                }
                snprintf(network->video_address,
                         sizeof(network->video_address),
                         "rtp://%s:%d", receive_address, port);
                snprintf(network->video_sdp,
                         sizeof(network->video_sdp),
                         "v=0\r\n"
                         "o=- 0 0 IN IP4 %s\r\n"
                         "s=RTP Video\r\n"
                         "c=IN IP4 %s\r\n"
                         "t=0 0\r\n"
                         "m=video %d RTP/AVP 96\r\n"
                         "a=rtpmap:96 H264/90000\r\n"
                         "a=fmtp:96 packetization-mode=1\r\n"
                         "a=recvonly\r\n",
                         receive_address, receive_address, port);
            }
        } else if (strncmp(line, "m=audio ", 8) == 0) {
            int port = 0;
            if (sscanf(line + 8, "%d", &port) == 1) {
                AVStream *stream = avformat_new_stream(network->format, NULL);
                if (stream) {
                    stream->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
                    stream->codecpar->codec_id = AV_CODEC_ID_OPUS;
                    stream->codecpar->sample_rate = 48000;
                    av_channel_layout_default(
                        &stream->codecpar->ch_layout, 2);
                    network->audio_index = (int)stream->index;
                }
                snprintf(network->audio_address,
                         sizeof(network->audio_address),
                         "rtp://%s:%d", receive_address, port);
                snprintf(network->audio_sdp,
                         sizeof(network->audio_sdp),
                         "v=0\r\n"
                         "o=- 0 0 IN IP4 %s\r\n"
                         "s=RTP Audio\r\n"
                         "c=IN IP4 %s\r\n"
                         "t=0 0\r\n"
                         "m=audio %d RTP/AVP 97\r\n"
                         "a=rtpmap:97 opus/48000/2\r\n"
                         "a=fmtp:97 useinbandfec=1\r\n"
                         "a=recvonly\r\n",
                         receive_address, receive_address, port);
            }
        }

        if (!end)
            break;
        line = end + 1;
    }
    free(data);
    if (network->video_index >= 0 &&
        sprop_parameter_sets[0]) {
        AVStream *video_stream =
            network->format->streams[network->video_index];
        char *sps = sprop_parameter_sets;
        char *pps = strchr(sps, ',');
        size_t sps_b64_size = pps ? (size_t)(pps - sps)
                                  : strlen(sps);
        if (pps) {
            *pps = '\0';
            pps++;
        }
        uint8_t *sps_decoded =
            av_malloc(sps_b64_size);
        uint8_t *pps_decoded =
            pps ? av_malloc(strlen(pps)) : NULL;
        int sps_decoded_size =
            sps_decoded
                ? av_base64_decode(sps_decoded, sps,
                                   (int)sps_b64_size)
                : 0;
        int pps_decoded_size =
            pps_decoded
                ? av_base64_decode(pps_decoded, pps,
                                   (int)strlen(pps))
                : 0;
        size_t sps_size =
            sps_decoded_size > 0
                ? (size_t)sps_decoded_size : 0;
        size_t pps_size =
            pps_decoded_size > 0
                ? (size_t)pps_decoded_size : 0;
        size_t extradata_size =
            sps_size + pps_size + 8;
        uint8_t *extradata =
            av_malloc(extradata_size +
                      AV_INPUT_BUFFER_PADDING_SIZE);
        if (extradata) {
            size_t position = 0;
            extradata[position++] = 0;
            extradata[position++] = 0;
            extradata[position++] = 0;
            extradata[position++] = 1;
            if (sps_decoded_size > 0) {
                memcpy(extradata + position,
                       sps_decoded,
                       (size_t)sps_decoded_size);
                position += (size_t)sps_decoded_size;
            }
            if (pps_decoded_size > 0) {
                extradata[position++] = 0;
                extradata[position++] = 0;
                extradata[position++] = 0;
                extradata[position++] = 1;
                memcpy(extradata + position,
                       pps_decoded,
                       (size_t)pps_decoded_size);
                position += (size_t)pps_decoded_size;
            }
            av_freep(&video_stream->codecpar->extradata);
            video_stream->codecpar->extradata =
                av_malloc(position +
                          AV_INPUT_BUFFER_PADDING_SIZE);
            if (video_stream->codecpar->extradata) {
                memcpy(video_stream->codecpar->extradata,
                       extradata, position);
                video_stream->codecpar->extradata_size =
                    (int)position;
                free(network->h264_parameter_sets);
                network->h264_parameter_sets =
                    malloc(position);
                if (network->h264_parameter_sets) {
                    memcpy(network->h264_parameter_sets,
                           extradata, position);
                    network->h264_parameter_sets_size = position;
                }
            }
            av_free(extradata);
        }
        av_free(sps_decoded);
        av_free(pps_decoded);
#ifdef DEBUG
        debug_log(
            "H264 sprop-parameter-sets decoded: SPS=%zu bytes, PPS=%zu bytes\n",
            sps_size,
            pps_size
        );
#else
        (void)sps_size;
        (void)pps_size;
#endif
    }
#ifdef DEBUG
    if (!sprop_parameter_sets[0]) {
        debug_log(
            "H264 SDP has no sprop-parameter-sets; SPS/PPS must arrive in RTP NAL units\n"
        );
    }
#endif
    return network->video_index >= 0 || network->audio_index >= 0 ? 0 : -1;
}

static void packet_queue_destroy(PacketQueue *queue)
{
    if (queue->mutex)
        SDL_LockMutex(queue->mutex);
    while (queue->head) {
        PacketQueueEntry *entry = queue->head;
        queue->head = entry->next;
        av_packet_free(&entry->packet);
        free(entry);
    }
    queue->tail = NULL;
    queue->count = 0;
    if (queue->mutex) {
        SDL_UnlockMutex(queue->mutex);
        SDL_DestroyMutex(queue->mutex);
        queue->mutex = NULL;
    }
}

static void packet_queue_push(PacketQueue *queue, AVPacket *packet)
{
    PacketQueueEntry *entry = malloc(sizeof(*entry));
    if (!entry)
        return;
    entry->packet = av_packet_alloc();
    av_packet_move_ref(entry->packet, packet);
    entry->next = NULL;

    SDL_LockMutex(queue->mutex);
    if (queue->tail)
        queue->tail->next = entry;
    else
        queue->head = entry;
    queue->tail = entry;
    queue->count++;
    while (queue->count > 64 && queue->head) {
        PacketQueueEntry *overflow = queue->head;
        queue->head = overflow->next;
        if (!queue->head)
            queue->tail = NULL;
        queue->count--;
        queue->dropped_packets++;
        av_packet_free(&overflow->packet);
        free(overflow);
    }
    SDL_UnlockMutex(queue->mutex);
}

static int demux_interrupt_callback(void *opaque)
{
    Network *network = opaque;
    return SDL_AtomicGet(&network->stop);
}

static int rtp_strip_header(AVPacket *packet, int payload_type,
                            uint8_t **payload, size_t *payload_size)
{
    if (packet->size < 12)
        return 0;
    uint8_t first = packet->data[0];
    uint8_t second = packet->data[1];
    if ((first & 0xc0) != 0x80)
        return 0;
    if ((second & 0x7f) != payload_type)
        return 0;

    size_t header_size = 12 + ((first & 0x0f) * 4);
    if (packet->size < (int)header_size)
        return 0;
    if (first & 0x10) {
        if (header_size + 4 > (size_t)packet->size)
            return 0;
        uint16_t extension_words =
            ((uint16_t)packet->data[header_size + 2] << 8) |
            packet->data[header_size + 3];
        size_t extension_size =
            4 + (size_t)extension_words * 4;
        if (header_size + extension_size >
            (size_t)packet->size)
            return 0;
        header_size += extension_size;
    }
    if (first & 0x20) {
        size_t padding = packet->data[packet->size - 1];
        if (padding > packet->size - (int)header_size)
            return 0;
        packet->size -= (int)padding;
    }
    *payload = packet->data + header_size;
    *payload_size = (size_t)(packet->size - (int)header_size);
    return 1;
}

static int append_annexb(Network *network,
                         uint8_t nal_header,
                         const uint8_t *nal_data,
                         size_t nal_data_size)
{
    size_t required =
        network->h264_fragment_size + 4 + 1 + nal_data_size;
    if (required > network->h264_fragment_capacity) {
        size_t capacity =
            required > 131072 ? required : 131072;
        uint8_t *buffer =
            realloc(network->h264_fragment, capacity);
        if (!buffer)
            return 0;
        network->h264_fragment = buffer;
        network->h264_fragment_capacity = capacity;
    }
    uint8_t *out =
        network->h264_fragment + network->h264_fragment_size;
    out[0] = 0;
    out[1] = 0;
    out[2] = 0;
    out[3] = 1;
    out[4] = nal_header;
    if (nal_data_size)
        memcpy(out + 5, nal_data, nal_data_size);
    network->h264_fragment_size = required;
    return 1;
}

static int append_annexb_fragment(Network *network,
                                  const uint8_t *data,
                                  size_t data_size)
{
    size_t required = network->h264_fragment_size + data_size;
    if (required > network->h264_fragment_capacity) {
        size_t capacity =
            required > 131072 ? required : 131072;
        uint8_t *buffer =
            realloc(network->h264_fragment, capacity);
        if (!buffer)
            return 0;
        network->h264_fragment = buffer;
        network->h264_fragment_capacity = capacity;
    }
    memcpy(network->h264_fragment +
               network->h264_fragment_size,
           data, data_size);
    network->h264_fragment_size = required;
    return 1;
}

static int append_h264_parameter_sets(Network *network)
{
    if (!network->h264_parameter_sets ||
        network->h264_parameter_sets_size == 0)
        return 1;
    size_t required =
        network->h264_fragment_size +
        network->h264_parameter_sets_size;
    if (required > network->h264_fragment_capacity) {
        size_t capacity =
            required > 131072 ? required : 131072;
        uint8_t *buffer =
            realloc(network->h264_fragment, capacity);
        if (!buffer)
            return 0;
        network->h264_fragment = buffer;
        network->h264_fragment_capacity = capacity;
    }
    memcpy(network->h264_fragment +
               network->h264_fragment_size,
           network->h264_parameter_sets,
           network->h264_parameter_sets_size);
    network->h264_fragment_size = required;
    return 1;
}

static int cache_h264_parameter_sets(Network *network,
                                     const uint8_t *nal,
                                     size_t nal_size)
{
    if (!nal || !nal_size)
        return 0;
    uint8_t nal_type = nal[0] & 0x1f;
    if (nal_type != 7 && nal_type != 8)
        return 0;
#ifdef DEBUG
    debug_log("H264 cache parameter set type=%u size=%zu\n",
              nal_type, nal_size);
#endif

    size_t old_size = network->h264_parameter_sets_size;
    for (size_t i = 0;
         i + 4 + nal_size <= old_size;) {
        if (network->h264_parameter_sets[i] == 0 &&
            network->h264_parameter_sets[i + 1] == 0 &&
            network->h264_parameter_sets[i + 2] == 0 &&
            network->h264_parameter_sets[i + 3] == 1 &&
            memcmp(network->h264_parameter_sets + i + 4,
                   nal, nal_size) == 0)
            return 1;
        i++;
    }

    size_t required = old_size + 4 + nal_size;
    uint8_t *sets = realloc(
        network->h264_parameter_sets, required);
    if (!sets)
        return 0;
    network->h264_parameter_sets = sets;
    size_t position = old_size;
    sets[position++] = 0;
    sets[position++] = 0;
    sets[position++] = 0;
    sets[position++] = 1;
    memcpy(sets + position, nal, nal_size);
    network->h264_parameter_sets_size =
        position + nal_size;
    return 1;
}

#if defined(__SWITCH__) || (!defined(_WIN32))
static void configure_udp_receive_buffer(int socket_fd)
{
    int requested_size = 4 * 1024 * 1024;
    setsockopt(socket_fd, SOL_SOCKET, SO_RCVBUF,
               &requested_size, sizeof(requested_size));
}
#endif

static int depacketize_h264(Network *network, AVPacket *packet)
{
    uint8_t *payload = NULL;
    size_t payload_size = 0;
    if (!rtp_strip_header(packet, 96, &payload, &payload_size))
        return 0;
    if (!payload_size)
        return 0;

    uint32_t rtp_timestamp =
        ((uint32_t)packet->data[4] << 24) |
        ((uint32_t)packet->data[5] << 16) |
        ((uint32_t)packet->data[6] << 8) |
        packet->data[7];
    uint16_t rtp_sequence =
        ((uint16_t)packet->data[2] << 8) |
        packet->data[3];
    uint32_t rtp_ssrc =
        ((uint32_t)packet->data[8] << 24) |
        ((uint32_t)packet->data[9] << 16) |
        ((uint32_t)packet->data[10] << 8) |
        packet->data[11];
    if (!network->h264_ssrc_valid ||
        network->h264_ssrc != rtp_ssrc) {
#ifdef DEBUG
        if (network->h264_ssrc_valid)
            debug_log("RTP SSRC changed: previous=%08x current=%08x; resetting sequence state\n",
                      network->h264_ssrc, rtp_ssrc);
#endif
        network->h264_ssrc = rtp_ssrc;
        network->h264_ssrc_valid = 1;
        network->h264_last_sequence = rtp_sequence;
        network->h264_fragment_active = 0;
        network->h264_fragment_size = 0;
    }
    int marker = (packet->data[1] & 0x80) != 0;
    uint8_t incoming_nal_type = payload[0] & 0x1f;
#ifdef DEBUG
    static Uint64 rtp_debug_packet_count;
    rtp_debug_packet_count++;
    if (incoming_nal_type == 28 && payload_size >= 2) {
        uint8_t fu_nal_type = payload[1] & 0x1f;
        int start = (payload[1] & 0x80) != 0;
        int end = (payload[1] & 0x40) != 0;
        if (start || end ||
            rtp_debug_packet_count <= 20)
            debug_log("RTP seq=%u ts=%u marker=%d FU-A type=%u start=%d end=%d payload=%zu\n",
                      rtp_sequence, rtp_timestamp, marker,
                      fu_nal_type, start, end, payload_size);
    } else if (incoming_nal_type == 24 ||
               incoming_nal_type >= 1 && incoming_nal_type <= 9 ||
               rtp_debug_packet_count <= 20) {
        debug_log("RTP seq=%u ts=%u marker=%d NAL type=%u payload=%zu\n",
                  rtp_sequence, rtp_timestamp, marker,
                  incoming_nal_type, payload_size);
    }
#endif
    if (network->h264_last_sequence &&
        rtp_sequence != network->h264_last_sequence &&
        rtp_sequence !=
            (uint16_t)(network->h264_last_sequence + 1)) {
        uint16_t forward_distance =
            (uint16_t)(rtp_sequence -
                       network->h264_last_sequence);
        if (forward_distance < 32768) {
#ifdef DEBUG
            debug_log("RTP gap: previous seq=%u current seq=%u missing=%u ts=%u type=%u wait_for_idr=%d\n",
                      network->h264_last_sequence, rtp_sequence,
                      forward_distance - 1, rtp_timestamp,
                      incoming_nal_type, network->h264_wait_for_idr);
#endif
            network->h264_fragment_active = 0;
            network->h264_fragment_size = 0;
        }
    }
    network->h264_last_sequence = rtp_sequence;

    uint8_t nal_type = payload[0] & 0x1f;
    if (nal_type >= 1 && nal_type <= 23) {
        if (network->h264_fragment_active) {
            network->h264_fragment_active = 0;
            network->h264_fragment_size = 0;
        }
        if (nal_type == 7 || nal_type == 8) {
            cache_h264_parameter_sets(
                network, payload, payload_size);
            return 0;
        }
        if (nal_type == 6 || nal_type == 9)
            return 0;
        if (network->h264_wait_for_idr && nal_type != 5)
            return 0;
        if (nal_type == 1 && !network->h264_seen_idr)
            return 0;
        if (network->h264_fragment_size &&
            network->h264_fragment_timestamp != rtp_timestamp) {
            network->h264_fragment_size = 0;
            network->h264_fragment_active = 0;
        }
        network->h264_fragment_timestamp = rtp_timestamp;
        if (nal_type == 5)
            append_h264_parameter_sets(network);
        if (!append_annexb(network, payload[0], payload + 1,
                           payload_size - 1))
            return 0;
        if (nal_type == 5)
            network->h264_seen_idr = 1;
        if (nal_type == 5)
            network->h264_wait_for_idr = 0;
        if (!marker && nal_type != 5)
            return 0;
    } else if (nal_type == 24) {
        network->h264_fragment_size = 0;
        network->h264_fragment_active = 0;
        network->h264_fragment_timestamp = rtp_timestamp;
        size_t offset = 1;
        while (offset < payload_size) {
            if (offset + 2 > payload_size)
                return 0;
            uint16_t nal_size =
                ((uint16_t)payload[offset] << 8) |
                payload[offset + 1];
            offset += 2;
            if (!nal_size || offset + nal_size > payload_size)
                return 0;
            uint8_t stap_nal_type =
                payload[offset] & 0x1f;
            if (stap_nal_type == 7 ||
                stap_nal_type == 8) {
                cache_h264_parameter_sets(
                    network, payload + offset, nal_size);
                offset += nal_size;
                continue;
            }
            if (stap_nal_type == 6 ||
                stap_nal_type == 9) {
                offset += nal_size;
                continue;
            }
            if (stap_nal_type == 1 &&
                !network->h264_seen_idr) {
                offset += nal_size;
                continue;
            }
            if (network->h264_wait_for_idr &&
                stap_nal_type != 5) {
                offset += nal_size;
                continue;
            }
            if (stap_nal_type == 5 &&
                !append_h264_parameter_sets(network))
                return 0;
            if (!append_annexb(network, payload[offset],
                               payload + offset + 1, nal_size - 1))
                return 0;
            if (stap_nal_type == 5)
            {
                network->h264_seen_idr = 1;
                network->h264_wait_for_idr = 0;
            }
            offset += nal_size;
        }
        if (!((packet->data[1] & 0x80) != 0))
            return 0;
    } else if (nal_type == 28 && payload_size >= 2) {
        uint8_t fu_header = payload[1];
        uint8_t fu_nal_type = fu_header & 0x1f;
        uint16_t sequence =
            ((uint16_t)packet->data[2] << 8) |
            packet->data[3];
        int start = (fu_header & 0x80) != 0;
        int end = (fu_header & 0x40) != 0;
        if (fu_nal_type == 7 || fu_nal_type == 8) {
            if (start) {
                network->h264_fragment_size = 0;
                network->h264_fragment_active = 1;
                network->h264_fragment_sequence = sequence;
                network->h264_fragment_timestamp = rtp_timestamp;
                if (!append_annexb_fragment(
                        network, payload + 2, payload_size - 2))
                    return 0;
            } else {
                if (!network->h264_fragment_active ||
                    network->h264_fragment_timestamp != rtp_timestamp ||
                    sequence !=
                        (uint16_t)(network->h264_fragment_sequence + 1)) {
#ifdef DEBUG
                    debug_log("FU-A discontinuity: ts=%u current_seq=%u active_ts=%u active_seq=%u type=%u\n",
                              rtp_timestamp, sequence,
                              network->h264_fragment_timestamp,
                              network->h264_fragment_sequence,
                              fu_nal_type);
#endif
                    network->h264_fragment_active = 0;
                    network->h264_fragment_size = 0;
                    return 0;
                }
                if (!append_annexb_fragment(
                        network, payload + 2, payload_size - 2))
                    return 0;
            }
            network->h264_fragment_sequence = sequence;
            if (!end)
                return 0;
            network->h264_fragment_active = 0;
            uint8_t nal_header =
                (payload[0] & 0xe0) | fu_nal_type;
            uint8_t *nal = malloc(network->h264_fragment_size + 1);
            if (!nal)
                return 0;
            nal[0] = nal_header;
            memcpy(nal + 1, network->h264_fragment,
                   network->h264_fragment_size);
            cache_h264_parameter_sets(
                network, nal, network->h264_fragment_size + 1);
            free(nal);
            network->h264_fragment_size = 0;
            return 0;
        }
        if (fu_nal_type == 6 || fu_nal_type == 9)
            return 0;
        if (network->h264_wait_for_idr &&
            fu_nal_type != 5)
            return 0;
        if (fu_nal_type == 1 && !network->h264_seen_idr)
            return 0;
        if (start) {
            if (network->h264_fragment_active) {
                network->h264_fragment_size = 0;
            }
            network->h264_fragment_sequence = sequence;
            network->h264_fragment_active = 1;
            network->h264_fragment_timestamp = rtp_timestamp;
            if (fu_nal_type == 5 &&
                !append_h264_parameter_sets(network))
                return 0;
            if (fu_nal_type == 5)
                network->h264_wait_for_idr = 0;
            uint8_t nal_header =
                (payload[0] & 0xe0) | fu_nal_type;
            if (!append_annexb(network, nal_header,
                               payload + 2, payload_size - 2))
                return 0;
        } else {
            if (!network->h264_fragment_active)
                return 0;
            else if (network->h264_fragment_timestamp != rtp_timestamp ||
                sequence !=
                    (uint16_t)(network->h264_fragment_sequence + 1)) {
#ifdef DEBUG
                debug_log("FU-A discontinuity: ts=%u current_seq=%u active_ts=%u active_seq=%u type=%u\n",
                          rtp_timestamp, sequence,
                          network->h264_fragment_timestamp,
                          network->h264_fragment_sequence,
                          fu_nal_type);
#endif
                network->h264_fragment_active = 0;
                network->h264_fragment_size = 0;
                return 0;
            } else {
                if (!append_annexb_fragment(network, payload + 2,
                                            payload_size - 2))
                    return 0;
            }
        }
        if (network->h264_fragment_active) {
            network->h264_fragment_sequence = sequence;
            if (end) {
                network->h264_fragment_active = 0;
                if (fu_nal_type == 5)
                    network->h264_seen_idr = 1;
            }
        }
    } else {
        return 0;
    }

    if (network->h264_fragment_active)
        return 0;
    if (!network->h264_fragment_size)
        return 0;
    av_packet_unref(packet);
    uint8_t *data = av_malloc(network->h264_fragment_size);
    if (!data)
        return 0;
    memcpy(data, network->h264_fragment,
           network->h264_fragment_size);
    av_packet_from_data(packet, data,
                        (int)network->h264_fragment_size);
    packet->pts = (int64_t)rtp_timestamp;
    packet->dts = (int64_t)rtp_timestamp;
#ifdef DEBUG
    uint8_t first_nal = 0;
    uint8_t nal_types[16];
    size_t nal_count = 0;
    for (size_t i = 0; i + 4 < network->h264_fragment_size; i++) {
        size_t nal_start = 0;
        if (data[i] == 0 && data[i + 1] == 0 &&
            data[i + 2] == 1)
            nal_start = i + 3;
        else if (data[i] == 0 && data[i + 1] == 0 &&
                 data[i + 2] == 0 && data[i + 3] == 1)
            nal_start = i + 4;
        if (nal_start && nal_count < 16) {
            nal_types[nal_count++] = data[nal_start] & 0x1f;
            if (!first_nal)
                first_nal = data[nal_start] & 0x1f;
        }
    }
    debug_log("H264 AU emit ts=%u size=%zu first_nal=%u nal_count=%zu",
              rtp_timestamp, network->h264_fragment_size,
              first_nal, nal_count);
    for (size_t i = 0; i < nal_count; i++)
        debug_log(" %u", nal_types[i]);
    debug_log(" wait_for_idr=%d seen_idr=%d\n",
              network->h264_wait_for_idr,
              network->h264_seen_idr);
#endif
    network->h264_fragment_size = 0;
    network->h264_fragment_active = 0;
    return 1;
}

static int demux_thread(void *opaque)
{
    Network *network = opaque;
#ifdef DEBUG
    debug_log("RTP demux thread body started\n");
    debug_log("video format pointer: %p\n", (void *)network->video_format);
    debug_log("audio format pointer: %p\n", (void *)network->audio_format);
#endif
#ifdef __SWITCH__
    network->video_socket = -1;
    network->audio_socket = -1;
    if (R_FAILED(socketInitializeDefault())) {
#ifdef DEBUG
        debug_log("socketInitializeDefault failed\n");
#endif
    }

    int video_port = 5004;
    int audio_port = 5006;
    char *video_port_text = strrchr(network->video_address, ':');
    char *audio_port_text = strrchr(network->audio_address, ':');
    if (video_port_text)
        video_port = atoi(video_port_text + 1);
    if (audio_port_text)
        audio_port = atoi(audio_port_text + 1);

    network->video_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    network->audio_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (network->video_socket >= 0)
        configure_udp_receive_buffer(network->video_socket);
    if (network->audio_socket >= 0)
        configure_udp_receive_buffer(network->audio_socket);

    struct sockaddr_in video_addr;
    memset(&video_addr, 0, sizeof(video_addr));
    video_addr.sin_family = AF_INET;
    video_addr.sin_port = htons((uint16_t)video_port);
    video_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(network->video_socket, (struct sockaddr *)&video_addr,
             sizeof(video_addr)) < 0) {
#ifdef DEBUG
        debug_log("video UDP bind failed: %d (%s)\n",
                  errno, strerror(errno));
#endif
    } else {
#ifdef DEBUG
        debug_log("video UDP bind succeeded on port %d\n", video_port);
#endif
    }

    struct sockaddr_in audio_addr;
    memset(&audio_addr, 0, sizeof(audio_addr));
    audio_addr.sin_family = AF_INET;
    audio_addr.sin_port = htons((uint16_t)audio_port);
    audio_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(network->audio_socket, (struct sockaddr *)&audio_addr,
             sizeof(audio_addr)) < 0) {
#ifdef DEBUG
        debug_log("audio UDP bind failed: %d (%s)\n",
                  errno, strerror(errno));
#endif
    } else {
#ifdef DEBUG
        debug_log("audio UDP bind succeeded on port %d\n", audio_port);
#endif
    }

    struct pollfd sockets[2] = {
        { network->video_socket, POLLIN, 0 },
        { network->audio_socket, POLLIN, 0 },
    };
    AVPacket *packet = av_packet_alloc();
    while (!SDL_AtomicGet(&network->stop)) {
        int poll_result = poll(sockets, 2, 100);
        if (poll_result > 0) {
            uint8_t datagram[65536];
            if (sockets[0].revents & POLLIN) {
                ssize_t length = recvfrom(network->video_socket,
                                          datagram, sizeof(datagram),
                                          0, NULL, NULL);
                if (length > 0) {
                    av_packet_unref(packet);
                    uint8_t *data = av_malloc((size_t)length);
                    if (data) {
                        memcpy(data, datagram, (size_t)length);
                        av_packet_from_data(packet, data, (int)length);
                        if (depacketize_h264(network, packet)) {
                            packet->stream_index = network->video_index;
                            network->video_packets_received++;
                            network->video_bytes_received += packet->size;
                            packet_queue_push(&network->queue, packet);
                        }
                    }
                }
            }
            if (sockets[1].revents & POLLIN) {
                ssize_t length = recvfrom(network->audio_socket,
                                          datagram, sizeof(datagram),
                                          0, NULL, NULL);
                if (length > 0) {
                    av_packet_unref(packet);
                    uint8_t *data = av_malloc((size_t)length);
                    if (data) {
                        memcpy(data, datagram, (size_t)length);
                        av_packet_from_data(packet, data, (int)length);
                        uint8_t *payload = NULL;
                        size_t payload_size = 0;
                        if (rtp_strip_header(packet, 97, &payload,
                                             &payload_size)) {
                            uint8_t *audio_data =
                                av_malloc(payload_size);
                            if (audio_data) {
                                memcpy(audio_data, payload,
                                       payload_size);
                                av_packet_unref(packet);
                                av_packet_from_data(packet, audio_data,
                                                    (int)payload_size);
                                packet->stream_index =
                                    network->audio_index;
                                network->audio_packets_received++;
                                network->audio_bytes_received +=
                                    packet->size;
                                packet_queue_push(&network->queue, packet);
                            }
                        }
                    }
                }
            }
        }
    }
    av_packet_free(&packet);
    if (network->video_socket >= 0)
        close(network->video_socket);
    if (network->audio_socket >= 0)
        close(network->audio_socket);
    socketExit();
    return 0;
#else
    int video_port = 5004;
    int audio_port = 5006;
    char *video_port_text = strrchr(network->video_address, ':');
    char *audio_port_text = strrchr(network->audio_address, ':');
    if (video_port_text)
        video_port = atoi(video_port_text + 1);
    if (audio_port_text)
        audio_port = atoi(audio_port_text + 1);

    network->video_socket =
        network->video_address[0]
            ? socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP) : -1;
    network->audio_socket =
        network->audio_address[0]
            ? socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP) : -1;

    if (network->video_socket >= 0) {
        configure_udp_receive_buffer(network->video_socket);
        int reuse = 1;
        setsockopt(network->video_socket, SOL_SOCKET, SO_REUSEADDR,
                   &reuse, sizeof(reuse));
        struct sockaddr_in video_addr;
        memset(&video_addr, 0, sizeof(video_addr));
        video_addr.sin_family = AF_INET;
        video_addr.sin_port = htons((uint16_t)video_port);
        video_addr.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(network->video_socket,
                 (struct sockaddr *)&video_addr,
                 sizeof(video_addr)) < 0) {
            close(network->video_socket);
            network->video_socket = -1;
        } else {
            int flags = fcntl(network->video_socket, F_GETFL, 0);
            if (flags >= 0)
                fcntl(network->video_socket, F_SETFL,
                      flags | O_NONBLOCK);
#ifdef DEBUG
            int actual_video_buffer = 0;
            socklen_t actual_video_buffer_size =
                sizeof(actual_video_buffer);
            getsockopt(network->video_socket, SOL_SOCKET, SO_RCVBUF,
                       &actual_video_buffer,
                       &actual_video_buffer_size);
            debug_log("video UDP receive buffer=%d bytes\n",
                      actual_video_buffer);
#endif
        }
    }
    if (network->audio_socket >= 0) {
        configure_udp_receive_buffer(network->audio_socket);
        int reuse = 1;
        setsockopt(network->audio_socket, SOL_SOCKET, SO_REUSEADDR,
                   &reuse, sizeof(reuse));
        struct sockaddr_in audio_addr;
        memset(&audio_addr, 0, sizeof(audio_addr));
        audio_addr.sin_family = AF_INET;
        audio_addr.sin_port = htons((uint16_t)audio_port);
        audio_addr.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(network->audio_socket,
                 (struct sockaddr *)&audio_addr,
                 sizeof(audio_addr)) < 0) {
            close(network->audio_socket);
            network->audio_socket = -1;
        } else {
            int flags = fcntl(network->audio_socket, F_GETFL, 0);
            if (flags >= 0)
                fcntl(network->audio_socket, F_SETFL,
                      flags | O_NONBLOCK);
        }
    }

    AVPacket *packet = av_packet_alloc();
    uint8_t datagram[65536];
    Uint32 log_started_ms = SDL_GetTicks();
    Uint64 video_datagrams = 0;
    Uint64 audio_datagrams = 0;
    Uint64 baseline_video_packets = network->video_packets_received;
    Uint64 baseline_audio_packets = network->audio_packets_received;
    while (!SDL_AtomicGet(&network->stop)) {
        int received = 0;
        if (network->video_socket >= 0) {
            while (received < 4096) {
                ssize_t length = recvfrom(network->video_socket,
                                          datagram, sizeof(datagram),
                                          0, NULL, NULL);
                if (length <= 0)
                    break;
                received++;
                video_datagrams++;
                av_packet_unref(packet);
                uint8_t *data = av_malloc((size_t)length);
                if (data) {
                    memcpy(data, datagram, (size_t)length);
                    av_packet_from_data(packet, data, (int)length);
                    if (depacketize_h264(network, packet)) {
                        packet->stream_index = network->video_index;
                        network->video_packets_received++;
                        network->video_bytes_received += packet->size;
                        packet_queue_push(&network->queue, packet);
                    }
                }
            }
        }
        if (!received && network->audio_socket >= 0) {
            ssize_t length = recvfrom(network->audio_socket,
                                      datagram, sizeof(datagram), 0,
                                      NULL, NULL);
            if (length > 0) {
                audio_datagrams++;
            av_packet_unref(packet);
                uint8_t *data = av_malloc((size_t)length);
                if (data) {
                    memcpy(data, datagram, (size_t)length);
                    av_packet_from_data(packet, data, (int)length);
                uint8_t *payload = NULL;
                size_t payload_size = 0;
                if (rtp_strip_header(packet, 97, &payload,
                                     &payload_size)) {
                    uint8_t *audio_data = av_malloc(payload_size);
                    if (audio_data) {
                        memcpy(audio_data, payload, payload_size);
                        av_packet_unref(packet);
                        av_packet_from_data(packet, audio_data,
                                            (int)payload_size);
                        packet->stream_index = network->audio_index;
                        network->audio_packets_received++;
                        network->audio_bytes_received += packet->size;
                        packet_queue_push(&network->queue, packet);
                    }
                }
            }
        }
        }
        if (!received)
            SDL_Delay(1);
#ifdef DEBUG
        Uint32 now_ms = SDL_GetTicks();
        if (now_ms - log_started_ms >= 1000) {
            Uint64 video_packet_delta =
                network->video_packets_received -
                baseline_video_packets;
            Uint64 audio_packet_delta =
                network->audio_packets_received -
                baseline_audio_packets;
            debug_log("RTP summary video_datagrams=%llu video_AUs=%llu audio_datagrams=%llu audio_packets=%llu queue_depth=%zu wait_for_idr=%d\n",
                      (unsigned long long)video_datagrams,
                      (unsigned long long)video_packet_delta,
                      (unsigned long long)audio_datagrams,
                      (unsigned long long)audio_packet_delta,
                      network_queue_depth(network),
                      network->h264_wait_for_idr);
            log_started_ms = now_ms;
            video_datagrams = 0;
            audio_datagrams = 0;
            baseline_video_packets = network->video_packets_received;
            baseline_audio_packets = network->audio_packets_received;
        }
#endif
    }
    av_packet_free(&packet);
    return 0;
#endif
}

int network_open(Network *network, const char *sdp_path)
{
    memset(network, 0, sizeof(*network));
    network_parse_address(network, sdp_path);
#ifdef DEBUG
    debug_log_begin();
    debug_log("SDP network open attempt\n");
    debug_log("requested SDP path: %s\n", sdp_path);
#ifdef DEBUG
    av_log_set_level(AV_LOG_DEBUG);
    av_log_set_callback(debug_ffmpeg_log);
#endif
#endif
    avformat_network_init();
    network->queue.mutex = SDL_CreateMutex();
    if (network_parse_media(network, sdp_path) == 0) {
#ifdef DEBUG
        debug_log("parsed SDP media locally\n");
        debug_log("video receive URL: %s\n",
                    network->video_address);
        debug_log("audio receive URL: %s\n",
                    network->audio_address);
#endif
        return 0;
    }

    const char *open_sdp_path = sdp_path;
    FallbackSdpReader *memory_reader = NULL;
    AVIOContext *memory_io = NULL;
    AVFormatContext *memory_format = NULL;
    const uint8_t *memory_sdp = NULL;
    size_t memory_sdp_size = 0;

    FILE *source = fopen(sdp_path, "rb");
    if (source) {
        if (fseek(source, 0, SEEK_END) == 0) {
            long size = ftell(source);
            if (size > 0) {
                rewind(source);
                memory_sdp = av_malloc((size_t)size);
                if (memory_sdp &&
                    fread((void *)memory_sdp, 1, (size_t)size, source) ==
                        (size_t)size) {
                    memory_sdp_size = (size_t)size;
                } else if (memory_sdp) {
                    av_free((void *)memory_sdp);
                    memory_sdp = NULL;
                }
            }
        }
        fclose(source);
#ifdef DEBUG
        debug_log("opened default/explicit SDP file: %s\n", sdp_path);
#endif
    } else if (is_default_sdp_path(sdp_path)) {
        memory_sdp = (const uint8_t *)fallback_sdp;
        memory_sdp_size = sizeof(fallback_sdp) - 1;
        strncpy(network->address, "0.0.0.0",
                sizeof(network->address) - 1);
        network->address[sizeof(network->address) - 1] = '\0';
#ifdef DEBUG
        debug_log("default SDP file missing; using built-in fallback SDP\n");
#endif
    }

    if (memory_sdp && memory_sdp_size > 0) {
        open_sdp_path = "memory://stream.sdp";
        memory_reader = calloc(1, sizeof(*memory_reader));
        uint8_t *memory_buffer =
            av_malloc(memory_sdp_size + AV_INPUT_BUFFER_PADDING_SIZE);
        if (memory_reader && memory_buffer) {
            memset(memory_buffer + memory_sdp_size, 0,
                   AV_INPUT_BUFFER_PADDING_SIZE);
            memcpy(memory_buffer, memory_sdp, memory_sdp_size);
            memory_reader->data = memory_buffer;
            memory_reader->size = memory_sdp_size;
            memory_reader->position = 0;
            memory_io = avio_alloc_context(
                memory_buffer,
                (int)memory_sdp_size,
                0,
                memory_reader,
                fallback_sdp_read,
                NULL,
                fallback_sdp_seek
            );
            if (memory_io) {
                memory_format = avformat_alloc_context();
                if (memory_format) {
                    memory_format->pb = memory_io;
                    memory_format->iformat = av_find_input_format("sdp");
                    network->sdp_io = memory_io;
                    network->sdp_reader = memory_reader;
                }
            }
        }
        if (memory_sdp != (const uint8_t *)fallback_sdp)
            av_free((void *)memory_sdp);
    }

    AVDictionary *options = NULL;
    av_dict_set(&options, "protocol_whitelist", "file,udp,rtp,rtcp", 0);
    av_dict_set(&options, "buffer_size", "4194304", 0);
    av_dict_set(&options, "reorder_queue_size", "0", 0);
    av_dict_set(&options, "timeout", "100000", 0);
    av_dict_set(&options, "rw_timeout", "100000", 0);
    av_dict_set(&options, "max_delay", "50000", 0);
    av_dict_set(&options, "analyzeduration", "0", 0);
    av_dict_set(&options, "probesize", "32", 0);
    av_dict_set(&options, "fpsprobesize", "0", 0);

    int error;
    if (memory_format) {
        network->format = memory_format;
        error = avformat_open_input(&network->format, open_sdp_path,
                                    memory_format->iformat, &options);
    } else {
        error = avformat_open_input(&network->format, open_sdp_path,
                                    NULL, &options);
    }
    av_dict_free(&options);
    if (error < 0) {
#ifdef DEBUG
        debug_log("initial avformat_open_input stream count: %u\n",
                    (unsigned)(network->format
                                    ? network->format->nb_streams
                                    : 0));
#endif
        if (memory_format &&
            memory_format->nb_streams >= 1) {
            network->format = memory_format;
#ifdef DEBUG
            debug_log("avformat_open_input returned invalid data but SDP streams were parsed; continuing\n");
#endif
            error = 0;
        }
    }
    if (error < 0) {
        av_error("Could not open SDP", error);
#ifdef DEBUG
        char av_error_text[AV_ERROR_MAX_STRING_SIZE];
        av_strerror(error, av_error_text, sizeof(av_error_text));
        debug_log("avformat_open_input failed\n");
        debug_log("requested path: %s\n", sdp_path);
        debug_log("effective path: %s\n", open_sdp_path);
        debug_log("AV error: %d (0x%x): %s\n",
                    error, (unsigned)error, av_error_text);
        debug_log("errno: %d (%s)\n", errno, strerror(errno));
        debug_log("parsed connection address: %s\n", network_address(network));
        debug_log("protocol whitelist: file,udp,rtp,rtcp\n");
#endif
        packet_queue_destroy(&network->queue);
        avformat_network_deinit();
        return -1;
    }

    network->format->flags |= AVFMT_FLAG_NOBUFFER | AVFMT_FLAG_FLUSH_PACKETS;
    network->format->interrupt_callback.callback = demux_interrupt_callback;
    network->format->interrupt_callback.opaque = network;

    av_dump_format(network->format, 0, sdp_path, 0);
    network->video_index =
        av_find_best_stream(network->format, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    network->audio_index =
        av_find_best_stream(network->format, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    network->has_video = network->video_index >= 0;
    network->has_audio = network->audio_index >= 0;
#ifdef DEBUG
    debug_log("avformat_open_input succeeded\n");
    debug_log("effective SDP path: %s\n", open_sdp_path);
    debug_log("format name: %s\n",
                network->format->iformat
                    ? network->format->iformat->name
                    : "unknown");
    debug_log("format URL: %s\n",
                network->format->url ? network->format->url : "none");
    debug_log("stream count: %u\n",
                (unsigned)network->format->nb_streams);
    debug_log("video stream index: %d\n", network->video_index);
    debug_log("audio stream index: %d\n", network->audio_index);
    debug_log("parsed connection address: %s\n",
                network_address(network));
#endif
    return 0;
}

int network_start(Network *network)
{
#ifdef DEBUG
    debug_log_begin();
    debug_log("RTP network start\n");
    debug_log("video receive URL: %s\n", network->video_address);
    debug_log("audio receive URL: %s\n", network->audio_address);
#endif
    network->thread =
        SDL_CreateThread(demux_thread, "RTP demux", network);
#ifdef DEBUG
    if (!network->thread) {
        debug_log("SDL_CreateThread(demux_thread) failed: %s\n",
                    SDL_GetError());
    } else {
        debug_log("RTP demux thread started\n");
    }
#endif
    return network->thread ? 0 : -1;
}

const char *network_address(const Network *network)
{
    return network->address[0] ? network->address : "Unknown";
}

size_t network_queue_depth(Network *network)
{
    size_t count = 0;
    SDL_LockMutex(network->queue.mutex);
    count = network->queue.count;
    SDL_UnlockMutex(network->queue.mutex);
    return count;
}

Uint64 network_dropped_packets(Network *network)
{
    Uint64 dropped;
    SDL_LockMutex(network->queue.mutex);
    dropped = network->queue.dropped_packets;
    SDL_UnlockMutex(network->queue.mutex);
    return dropped;
}

void network_disable_audio(Network *network)
{
    network->audio_index = -1;
    network->has_audio = 0;
}

void network_disable_video(Network *network)
{
    network->video_index = -1;
    network->has_video = 0;
}

int network_pop_packet(Network *network, AVPacket *packet)
{
    PacketQueue *queue = &network->queue;
    SDL_LockMutex(queue->mutex);
    PacketQueueEntry *entry = queue->head;
    if (!entry) {
        SDL_UnlockMutex(queue->mutex);
        return 0;
    }
    queue->head = entry->next;
    if (!queue->head)
        queue->tail = NULL;
    if (queue->count > 0)
        queue->count--;
    SDL_UnlockMutex(queue->mutex);

    av_packet_unref(packet);
    av_packet_move_ref(packet, entry->packet);
    av_packet_free(&entry->packet);
    free(entry);
    return 1;
}

void network_stop(Network *network)
{
#ifdef DEBUG
    debug_log("stopping RTP demux thread\n");
#endif
    SDL_AtomicSet(&network->stop, 1);
    if (network->thread)
        SDL_WaitThread(network->thread, NULL);
}

void network_close(Network *network)
{
#ifdef DEBUG
    debug_log("closing RTP network and SDP context\n");
#endif
    packet_queue_destroy(&network->queue);
    avformat_close_input(&network->format);
    avformat_close_input(&network->video_format);
    avformat_close_input(&network->audio_format);
    free(network->h264_fragment);
    network->h264_fragment = NULL;
    free(network->h264_parameter_sets);
    network->h264_parameter_sets = NULL;
    network->h264_parameter_sets_size = 0;
    free(network->video_sdp_reader);
    free(network->audio_sdp_reader);
    network->video_sdp_reader = NULL;
    network->audio_sdp_reader = NULL;
    free(network->sdp_reader);
    network->sdp_reader = NULL;
    network->sdp_io = NULL;
    avformat_network_deinit();
#ifdef DEBUG
    debug_log_shutdown();
#endif
}
