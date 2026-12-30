/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/hid.h>

static struct hid_driver hid_generic;

static int hid_special_driver(struct device_driver *driver, void *data)
{
    struct hid_driver *drv = to_hid_driver(driver);
    struct hid_device *hid = data;
    return drv != &hid_generic && hid_match_id(hid, drv->id_table) &&
           (!drv->match || drv->match(hid, false));
}

static bool hid_generic_match(struct hid_device *hid, bool ignore_special_driver)
{
    if (ignore_special_driver)
        return true;
    if (hid->quirks & HID_QUIRK_HAVE_SPECIAL_DRIVER)
        return false;
    return !bus_for_each_drv(&hid_bus_type, NULL, hid, hid_special_driver);
}

static int hid_generic_probe(struct hid_device *hid, const struct hid_device_id *id)
{
    (void)id;
    hid->quirks |= HID_QUIRK_INPUT_PER_APP;
    return hid_parse(hid) ?: hid_hw_start(hid, HID_CONNECT_DEFAULT);
}

static const struct hid_device_id hid_table[] = {
    { HID_DEVICE(HID_BUS_ANY, HID_GROUP_ANY, HID_ANY_ID, HID_ANY_ID) }, {}
};
MODULE_DEVICE_TABLE(hid, hid_table);

static struct hid_driver hid_generic = {
    .name = "hid-generic",
    .id_table = hid_table,
    .match = hid_generic_match,
    .probe = hid_generic_probe,
};
module_hid_driver(hid_generic);
