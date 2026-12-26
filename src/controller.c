/*
 * Controller driver registry.
 */

#include "../include/controller.h"
#include "../include/controllers/switch_pro.h"
#include "../include/controllers/switch_online.h"
#include "../include/controllers/xbox360.h"
#include "../include/controllers/xbox_one.h"
#include "../include/controllers/usb_hid.h"

#include <stddef.h>

/* --- Driver Registry --- */

#define MAX_DRIVERS 16

static const ControllerDriver *driver_registry[MAX_DRIVERS];
static int driver_count = 0;

void controller_driver_register(const ControllerDriver *drv)
{
    if (driver_count < MAX_DRIVERS)
        driver_registry[driver_count++] = drv;
}

const ControllerDriver *controller_driver_find(uint16_t vid, uint16_t pid)
{
    for (int i = 0; i < driver_count; i++) {
        if (driver_registry[i]->vendor_id == vid &&
            driver_registry[i]->product_id == pid)
            return driver_registry[i];
    }
    return NULL;
}

const ControllerDriver *controller_driver_find_by_type(ControllerType type)
{
    for (int i = 0; i < driver_count; i++) {
        if (driver_registry[i]->type == type)
            return driver_registry[i];
    }
    return NULL;
}

void controller_drivers_init(void)
{
    driver_count = 0;
    controller_driver_register(switch_pro_get_driver());
    for (int i = 0; switch_online_get_driver(i); i++)
        controller_driver_register(switch_online_get_driver(i));
    controller_driver_register(xbox360_get_driver());
    /* No VID/PID of their own: matched by interface, see transport/usb.c */
    controller_driver_register(xbox_one_get_driver());
    controller_driver_register(usb_hid_get_driver());
}
