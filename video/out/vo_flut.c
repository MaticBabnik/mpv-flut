/*
 * Pixelflut video output driver
 *
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * mpv is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with mpv.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#include <unistd.h>

#include "common/msg.h"
#include "options/m_option.h"
#include "vo.h"
#include "video/mp_image.h"
#include "video/sws_utils.h"
#include "video/img_format.h"

#define IMGFMT IMGFMT_Y8

// 4x4 Bayer ordered dither matrix, values 0..15
static const uint8_t bayer4[4][4] = {
    {0, 8, 2, 10},
    {12, 4, 14, 6},
    {3, 11, 1, 9},
    {15, 7, 13, 5},
};

// Threshold for Bayer cell b (0..15): (b*256 + 128) / 16
#define BAYER_THRESHOLD(b) (((b) * 256 + 128) / 16)

struct priv
{
    int cfg_width;
    int cfg_height;
    char *cfg_address;

    int sock;

    struct mp_image *frame;
    struct mp_sws_context *sws;
};

static int preinit(struct vo *vo)
{
    struct priv *p = vo->priv;

    p->sock = -1;

    if (!p->cfg_address || !p->cfg_address[0])
    {
        MP_ERR(vo, "No address specified. Use --vo-flut-address=ip:port\n");
        return -1;
    }

    if (p->cfg_width <= 0 || p->cfg_height <= 0)
    {
        MP_ERR(vo, "Invalid dimensions. Set --vo-flut-width and --vo-flut-height.\n");
        return -1;
    }

    // Parse "host:port"
    char host[256];
    char port[32];
    const char *last_colon = strrchr(p->cfg_address, ':');
    if (!last_colon)
    {
        MP_ERR(vo, "Address must be in host:port format.\n");
        return -1;
    }
    size_t host_len = last_colon - p->cfg_address;
    if (host_len >= sizeof(host))
    {
        MP_ERR(vo, "Host name too long.\n");
        return -1;
    }
    memcpy(host, p->cfg_address, host_len);
    host[host_len] = '\0';
    snprintf(port, sizeof(port), "%s", last_colon + 1);

    struct addrinfo hints = {
        .ai_family = AF_UNSPEC,
        .ai_socktype = SOCK_STREAM,
    };
    struct addrinfo *res = NULL;
    int r = getaddrinfo(host, port, &hints, &res);
    if (r != 0)
    {
        MP_ERR(vo, "Failed to resolve %s: %s\n", p->cfg_address, gai_strerror(r));
        return -1;
    }

    p->sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (p->sock < 0)
    {
        MP_ERR(vo, "Failed to create socket.\n");
        freeaddrinfo(res);
        return -1;
    }

    if (connect(p->sock, res->ai_addr, res->ai_addrlen) < 0)
    {
        MP_ERR(vo, "Failed to connect to %s.\n", p->cfg_address);
        freeaddrinfo(res);
        close(p->sock);
        p->sock = -1;
        return -1;
    }
    freeaddrinfo(res);

    p->sws = mp_sws_alloc(vo);
    p->sws->log = vo->log;
    mp_sws_enable_cmdline_opts(p->sws, vo->global);

    mp_msg(vo->log, MSGL_INFO, "Connected to %s, output size: %dx%d\n", p->cfg_address, p->cfg_width, p->cfg_height);

    return 0;
}

static int reconfig(struct vo *vo, struct mp_image_params *params)
{
    struct priv *p = vo->priv;

    vo->dwidth = p->cfg_width;
    vo->dheight = p->cfg_height;

    p->sws->src = *params;
    p->sws->dst = (struct mp_image_params){
        .imgfmt = IMGFMT,
        .w = p->cfg_width,
        .h = p->cfg_height,
        .p_w = 1,
        .p_h = 1,
    };

    if (mp_sws_reinit(p->sws) < 0)
        return -1;

    talloc_free(p->frame);
    p->frame = mp_image_alloc(IMGFMT, p->cfg_width, p->cfg_height);
    if (!p->frame)
        return -1;

    return 0;
}

static int query_format(struct vo *vo, int format)
{
    return 1;
}

static bool draw_frame(struct vo *vo, struct vo_frame *frame)
{
    struct priv *p = vo->priv;
    struct mp_image *src = frame->current;
    if (!src || !p->frame)
        return VO_TRUE;

    mp_sws_scale(p->sws, p->frame, src);
    return VO_TRUE;
}

static void flip_page(struct vo *vo)
{
    struct priv *p = vo->priv;
    if (p->sock < 0 || !p->frame)
        return;

    const int w = p->cfg_width;
    const int h = p->cfg_height;
    // Each pixel command: "w 65535 65535 1\n" = 16 bytes max
    const int cmd_max = 18;
    char *buf = talloc_array(NULL, char, (size_t)w * h * cmd_max);
    if (!buf)
        return;

    size_t off = 0;
    for (int y = 0; y < h; y++)
    {
        const uint8_t *row = p->frame->planes[0] + y * p->frame->stride[0];
        for (int x = 0; x < w; x++)
        {
            uint8_t gray = row[x];
            int threshold = BAYER_THRESHOLD(bayer4[y & 3][x & 3]);
            int bit = gray >= threshold ? 1 : 0;
            int n = snprintf(buf + off, cmd_max, "w %d %d %d\n", x, y, bit);
            if (n > 0)
                off += n;
        }
    }

    const char *ptr = buf;
    size_t remaining = off;
    while (remaining > 0)
    {
        ssize_t sent = send(p->sock, ptr, remaining, MSG_NOSIGNAL);
        if (sent <= 0)
            break;
        ptr += sent;
        remaining -= sent;
    }

    talloc_free(buf);
}

static int control(struct vo *vo, uint32_t request, void *data)
{
    return VO_NOTIMPL;
}

static void uninit(struct vo *vo)
{
    struct priv *p = vo->priv;
    talloc_free(p->frame);
    if (p->sock >= 0)
    {
        close(p->sock);
        p->sock = -1;
    }
}

#define OPT_BASE_STRUCT struct priv
const struct vo_driver video_out_flut = {
    .name = "flut",
    .description = "Pixelflut video output",
    .preinit = preinit,
    .query_format = query_format,
    .reconfig = reconfig,
    .control = control,
    .draw_frame = draw_frame,
    .flip_page = flip_page,
    .uninit = uninit,
    .priv_size = sizeof(struct priv),
    .options = (const struct m_option[]){
        {"width", OPT_INT(cfg_width), M_RANGE(1, 65535)},
        {"height", OPT_INT(cfg_height), M_RANGE(1, 65535)},
        {"address", OPT_STRING(cfg_address)},
        {0},
    },
    .options_prefix = "vo-flut",
};
