/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/uuid.h>
#include <linux/random.h>
#include <linux/ctype.h>
#include <linux/export.h>

/** @brief Check the canonical 8-4-4-4-12 hexadecimal UUID prefix. */
bool uuid_is_valid(const char *uuid)
{
    for (int i = 0; i < UUID_STRING_LEN; ++i) {
        char c = uuid[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') return false;
        } else if (!isxdigit(c)) return false;
    }
    return true;
}
EXPORT_SYMBOL(uuid_is_valid);

static void random_uuid_bytes(u8 *bytes, unsigned int version)
{
    get_random_bytes(bytes, 16);
    bytes[version] = (bytes[version] & 0x0f) | 0x40;
    bytes[8] = (bytes[8] & 0x3f) | 0x80;
}

/** @copydoc generate_random_uuid */
void generate_random_uuid(unsigned char uuid[16]) { random_uuid_bytes(uuid, 6); }
EXPORT_SYMBOL(generate_random_uuid);
/** @copydoc generate_random_guid */
void generate_random_guid(unsigned char guid[16]) { random_uuid_bytes(guid, 7); }
EXPORT_SYMBOL(generate_random_guid);
void uuid_gen(uuid_t *uuid) { generate_random_uuid(uuid->b); }
EXPORT_SYMBOL(uuid_gen);
void guid_gen(guid_t *guid) { generate_random_guid(guid->b); }
EXPORT_SYMBOL(guid_gen);
