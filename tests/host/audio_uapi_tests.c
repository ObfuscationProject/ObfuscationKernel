#include "ok/uapi/audio.h"

#include <stddef.h>

_Static_assert(sizeof(struct ok_audio_info) == 104, "info");
_Static_assert(offsetof(struct ok_audio_info, name) == 48, "name");
_Static_assert(sizeof(struct ok_audio_session) == 24, "session");
_Static_assert(sizeof(struct ok_audio_lease) == 32, "lease");
_Static_assert(offsetof(struct ok_audio_lease, generation) == 16, "owner");
_Static_assert(sizeof(struct ok_audio_config) == 48, "config");
_Static_assert(offsetof(struct ok_audio_config, format) == 24, "format");
_Static_assert(sizeof(struct ok_audio_status) == 104, "status");
_Static_assert(offsetof(struct ok_audio_status, submitted_frames) == 32, "frames");
_Static_assert(offsetof(struct ok_audio_status, timestamp_ns) == 72, "timestamp");
_Static_assert(offsetof(struct ok_audio_status, state) == 80, "state");
_Static_assert(offsetof(struct ok_audio_status, flags) == 100, "tail");
_Static_assert(OK_AUDIO_POSITION_UNCERTAIN == 1U, "position lower bound");
_Static_assert(OK_AUDIO_PERIOD_BYTES == OK_AUDIO_CHANNELS * 2 * OK_AUDIO_PERIOD_FRAMES, "one write");
_Static_assert(OK_AUDIO_TARGET * OK_AUDIO_PERIOD_FRAMES * 10 == OK_AUDIO_RATE, "prefill");
_Static_assert(OK_AUDIO_PERIOD_BYTES* OK_AUDIO_PERIODS == 23040, "bounded storage");

int main(void)
{
    const struct ok_audio_lease lease = {sizeof(lease), OK_AUDIO_UAPI_VERSION, 1, UINT64_C(0x0102030405060708), {0}};
    const unsigned char* bytes = (const unsigned char*)&lease;
#if defined(OK_AUDIO_MODEL_BIG_ENDIAN) || __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    return bytes[3] != 32 || bytes[16] != 1 || bytes[23] != 8;
#else
    return bytes[0] != 32 || bytes[16] != 8 || bytes[23] != 1;
#endif
}
