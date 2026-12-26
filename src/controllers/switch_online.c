/*
 * Nintendo Switch Online controllers over USB (see switch_online.h).
 */

#include "../../include/controllers/switch_online.h"
#include "../../include/controllers/switch_pro.h"
#include "../../include/pad_convert.h"
#include "../bluetooth/profiles.h"

#include <stdlib.h>

typedef struct {
    SwitchProPrivate   base;        /* first: switch_pro_setup and _build_output use it */
    const pad_profile *profile;
    pad_state          state;
    union { uint8_t bytes[PROFILE_CTX_MAX]; uint64_t align; } ctx;
} SwitchOnlinePrivate;

static int switch_online_init(Controller *ctrl)
{
    SwitchOnlinePrivate *priv = calloc(1, sizeof(*priv));
    if (!priv) return -1;

    priv->profile = profile_find(ctrl->driver->vendor_id, ctrl->driver->product_id);
    if (!priv->profile || !priv->profile->setup) {
        free(priv);
        return -1;
    }
    priv->profile->setup(priv->ctx.bytes, ctrl->driver->vendor_id, ctrl->driver->product_id);
    pad_state_reset(&priv->state);
    ctrl->priv = priv;
    return 0;
}

static int switch_online_parse_input(Controller *ctrl, const uint8_t *r, int len,
                                     NormalizedInput *out)
{
    SwitchOnlinePrivate *priv = ctrl->priv;
    if (len < 1 || priv->profile->parse(priv->ctx.bytes, r, len, &priv->state) == PARSE_NONE)
        return -1;
    pad_to_normalized(&priv->state, out);
    return 0;
}

static void switch_online_cleanup(Controller *ctrl)
{
    free(ctrl->priv);
    ctrl->priv = NULL;
}

#define MODEL(pid, label) {                          \
    .name         = label,                           \
    .type         = CTRL_TYPE_SWITCH_PRO,            \
    .vendor_id    = SWITCH_VID,                      \
    .product_id   = pid,                             \
    .init         = switch_online_init,              \
    .setup        = switch_pro_setup,                \
    .parse_input  = switch_online_parse_input,       \
    .build_output = switch_pro_build_output,         \
    .cleanup      = switch_online_cleanup,           \
}

static const ControllerDriver models[] = {
    MODEL(0x2017, "SNES Controller"),
    MODEL(0x2019, "N64 Controller"),
    MODEL(0x201A, "Mega Drive Controller"),
    MODEL(0x201E, "Mega Drive Controller"),
};

const ControllerDriver *switch_online_get_driver(int index)
{
    int count = (int)(sizeof(models) / sizeof(models[0]));
    return index >= 0 && index < count ? &models[index] : NULL;
}
