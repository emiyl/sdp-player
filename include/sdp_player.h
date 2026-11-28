#ifndef SDP_SDL_H
#define SDP_SDL_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct SdpPlayer SdpPlayer;

typedef struct SdpPlayerFrame {
    int stream_index;
    unsigned char *data;
    size_t size;
} SdpPlayerFrame;

typedef struct SdpPlayerVideoFrame {
    const unsigned char *planes[4];
    int linesizes[4];
    int width;
    int height;
} SdpPlayerVideoFrame;

typedef void (*SdpPlayerVideoCallback)(
    void *userdata,
    const SdpPlayerVideoFrame *frame
);

typedef void (*SdpPlayerAudioCallback)(
    void *userdata,
    const unsigned char *pcm,
    size_t size
);

typedef struct SdpPlayerOptions {
    int process_video;
    int process_audio;
    const char *profile_path;
    SdpPlayerVideoCallback video_callback;
    void *video_userdata;
    SdpPlayerAudioCallback audio_callback;
    void *audio_userdata;
} SdpPlayerOptions;

typedef struct SdpPlayerOptions SdpPlayerOptions;

void sdp_player_set_video_callback(
    SdpPlayer *player,
    SdpPlayerVideoCallback callback,
    void *userdata
);

void sdp_player_set_audio_callback(
    SdpPlayer *player,
    SdpPlayerAudioCallback callback,
    void *userdata
);

SdpPlayer *sdp_player_open(const char *sdp_path, const SdpPlayerOptions *options);
int sdp_player_poll(SdpPlayer *player, SdpPlayerFrame *frame);
void sdp_player_close(SdpPlayer *player);

#ifdef __cplusplus
}
#endif

#endif
