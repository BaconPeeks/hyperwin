#include "video_codec.h"

#include <android/api-level.h>
#include <stdio.h>

int main()
{
    hwd3d_video_caps caps{};
    const bool found = hwd3d_video_query_avc(&caps);
    printf("api=%d avc_hardware=%s profiles=0x%x max=%ux%u instances=%u\n", android_get_device_api_level(),
           found ? "yes" : "no", caps.profile_mask, caps.max_width, caps.max_height, caps.max_instances);
    return 0;
}
