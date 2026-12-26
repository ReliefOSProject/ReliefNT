/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/errno.h>
#include "../../drivers/net/iwl9000/firmware.h"
#include "../../drivers/net/iwl9000/protocol.h"

static uint8_t fixture[8192];
static size_t fixture_size;

/** @brief Encode one deterministic unaligned firmware scalar.
 * @param out Four writable bytes. @param value Host value.
 */
static void put32(void *out, uint32_t value)
{
    memcpy(out, &value, 4);
}

/** @brief Append one aligned firmware TLV to the bounded synthetic image.
 * @param type Firmware TLV type. @param data Borrowed payload.
 * @param length Payload size. @return Offset of the new TLV header.
 */
static size_t append(uint32_t type, const void *data, size_t length)
{
    size_t start = fixture_size;
    assert(length <= sizeof(fixture) - start - 8);
    put32(fixture + start, type);
    put32(fixture + start + 4, (uint32_t)length);
    memcpy(fixture + start + 8, data, length);
    fixture_size += 8 + ((length + 3) & ~(size_t)3);
    return start;
}

/** @brief Append one scalar metadata record.
 * @param type Firmware TLV type. @param value Encoded metadata value.
 */
static void scalar(uint32_t type, uint32_t value)
{
    append(type, &value, sizeof(value));
}

/** @brief Construct a minimal compatible two-image firmware container.
 * @return None, resets all bytes before rebuilding the fixture.
 */
static void valid_image(void)
{
    memset(fixture, 0, sizeof(fixture));
    fixture_size = sizeof(struct iwm_tlv_ucode_header);
    put32(fixture + 4, IWM_TLV_UCODE_MAGIC);
    put32(fixture + 72, 46);
    uint32_t section[] = {0x400000, 0xabcdef01};
    append(IWM_UCODE_TLV_SEC_RT, section, sizeof(section));
    scalar(IWM_UCODE_TLV_SEC_RT, IWL9000_CPU_SEPARATOR);
    section[0] = 0xc0080000;
    append(IWM_UCODE_TLV_SEC_RT, section, sizeof(section));
    append(IWM_UCODE_TLV_SEC_INIT, section, sizeof(section));
    scalar(IWM_UCODE_TLV_PHY_SKU, 0x330018);
    scalar(IWM_UCODE_TLV_NUM_OF_CPU, 2);
    scalar(IWM_UCODE_TLV_N_SCAN_CHANNELS, 52);
    scalar(IWM_UCODE_TLV_PROBE_MAX_LEN, 512);
    uint32_t api[] = {0, 1u << IWM_UCODE_TLV_API_NEW_VERSION};
    uint32_t capability[] = {0, 1u << IWM_UCODE_TLV_CAPA_UMAC_SCAN};
    append(IWM_UCODE_TLV_API_CHANGES_SET, api, sizeof(api));
    append(IWM_UCODE_TLV_ENABLED_CAPABILITIES, capability, sizeof(capability));
    capability[0] = 2;
    capability[1] = 1u << (IWM_UCODE_TLV_CAPA_MULTI_QUEUE_RX_SUPPORT - 64);
    append(IWM_UCODE_TLV_ENABLED_CAPABILITIES, capability, sizeof(capability));
    uint8_t commands[] = {1, 0, 3, 5, 2, 1, 0xff, 0xff, 3, 1, 99, 99};
    append(IWM_UCODE_TLV_CMD_VERSIONS, commands, sizeof(commands));
}

/** @brief Append a complete runtime paging layout with a short CSS block.
 * @return None, preserves the preceding INIT image without a CPU separator.
 */
static void paged_image(void)
{
    valid_image();
    scalar(IWM_UCODE_TLV_PAGING, 4096);
    scalar(IWM_UCODE_TLV_SEC_RT, IWL9000_PAGING_SEPARATOR);
    uint32_t css[] = {0, 0x12345678};
    append(IWM_UCODE_TLV_SEC_RT, css, sizeof(css));
    uint32_t pages[1025] = {0x1000000};
    append(IWM_UCODE_TLV_SEC_RT, pages, sizeof(pages));
    scalar(IWM_UCODE_TLV_SEC_RT, IWL9000_CPU_SEPARATOR);
}

/** @brief Check a failed parse clears every stale pointer in the caller's output.
 * @param data Borrowed malformed input. @param length Exact input length.
 * @param error Expected errno.
 */
static void reject(const void *data, size_t length, int error)
{
    struct iwl9000_firmware result, empty = {0};
    memset(&result, 0xa5, sizeof(result));
    assert(iwl9000_firmware_parse(data, length, &result) == error);
    assert(!memcmp(&result, &empty, sizeof(result)));
}

/** @brief Read and validate an optional actual API-46 firmware file.
 * @param path Exact test-only raw firmware path.
 */
static void real_image(const char *path)
{
    FILE *stream = fopen(path, "rb");
    assert(stream && !fseek(stream, 0, SEEK_END));
    long size = ftell(stream);
    assert(size > 0 && size <= IWL9000_FIRMWARE_LIMIT && !fseek(stream, 0, SEEK_SET));
    uint8_t *bytes = malloc((size_t)size + 1);
    assert(bytes && fread(bytes + 1, 1, (size_t)size, stream) == (size_t)size);
    assert(!fclose(stream));
    struct iwl9000_firmware result;
    int rc = iwl9000_firmware_parse(bytes + 1, (size_t)size, &result);
    if (rc) fprintf(stderr, "actual firmware parse failed: %d\n", rc);
    assert(!rc && result.version[0] == 46 && result.cpu_count == 2);
    assert(result.images[IWL9000_IMAGE_RUNTIME].count > 5);
    assert(result.images[IWL9000_IMAGE_INIT].count > 5);
    assert(result.paging_size && result.command_count);
    printf("Intel API-46 fixture: %ld bytes, runtime=%u init=%u paging=%u commands=%u\n",
           size, result.images[0].count, result.images[1].count, result.paging_size, result.command_count);
    free(bytes);
}

/** @brief Check CCMP capability negotiation and explicit unsupported key versions. */
static void key_versions(void)
{
    struct iwl9000_firmware firmware = {0};
    assert(!iwl9000_firmware_key_version(NULL));
    assert(iwl9000_firmware_key_version(&firmware) == 1);
    unsigned bit = IWM_UCODE_TLV_API_TKIP_MIC_KEYS;
    firmware.api[bit / 32] |= 1u << (bit % 32);
    assert(iwl9000_firmware_key_version(&firmware) == 2);
    firmware.command_count = 1;
    firmware.commands[0].group = IWM_LONG_GROUP;
    firmware.commands[0].opcode = IWM_ADD_STA_KEY;
    for (unsigned version = 0; version < 256; ++version) {
        firmware.commands[0].command = version;
        uint8_t expected = version == 99 || version == 255 ? 2 :
                           version == 1 || version == 2 ? version : 0;
        assert(iwl9000_firmware_key_version(&firmware) == expected);
    }
}

/** @brief Cover malformed extents, feature indices, command identities and mutations.
 * @param argc Optional actual firmware argument count.
 * @param argv Optional raw Intel firmware path.
 * @return Zero after all production parser assertions pass under sanitizers.
 */
int main(int argc, char **argv)
{
    key_versions();
    valid_image();
    struct iwl9000_firmware result;
    assert(!iwl9000_firmware_parse(fixture, fixture_size, &result));
    assert(result.images[0].count == 3 && result.images[1].count == 1);
    assert(result.images[0].cpu_count[0] == 1 && result.images[0].cpu_count[1] == 1);
    assert(result.images[0].cpu_start[1] == 2 && result.images[0].paging_index == UINT32_MAX);
    assert(result.images[1].cpu_count[0] == 1 && !result.images[1].cpu_count[1]);
    assert(iwl9000_firmware_api(&result, 20));
    assert(!iwl9000_firmware_api(&result, 256));
    assert(!iwl9000_firmware_capability(NULL, 0));
    assert(iwl9000_firmware_command_version(&result, 0, 1, false, 9) == 3);
    assert(iwl9000_firmware_command_version(&result, 0, 1, true, 9) == 5);
    assert(iwl9000_firmware_command_version(&result, 1, 2, false, 9) == 9);
    assert(iwl9000_firmware_command_version(&result, 1, 3, false, 9) == 9);
    assert(iwl9000_firmware_command_version(&result, 1, 3, true, 9) == 9);
    assert(iwl9000_firmware_command_version(&result, 1, 99, false, 9) == 9);
    for (size_t size = 0; size < sizeof(struct iwm_tlv_ucode_header); ++size)
        reject(fixture, size, -ENOEXEC);
    reject(NULL, fixture_size, -EINVAL);
    reject(fixture, (size_t)IWL9000_FIRMWARE_LIMIT + 1, -EFBIG);
    put32(fixture + 4, 0);
    reject(fixture, fixture_size, -ENOEXEC);
    valid_image();
    put32(fixture + 72, 45);
    reject(fixture, fixture_size, -EOPNOTSUPP);
    valid_image();
    put32(fixture + 92, UINT32_MAX);
    reject(fixture, fixture_size, -EBADMSG);
    valid_image();
    scalar(IWM_UCODE_TLV_NUM_OF_CPU, 3);
    reject(fixture, fixture_size, -EBADMSG);
    valid_image();
    uint32_t bits[] = {UINT32_MAX, UINT32_MAX};
    append(IWM_UCODE_TLV_API_CHANGES_SET, bits, sizeof(bits));
    reject(fixture, fixture_size, -EOPNOTSUPP);
    valid_image();
    scalar(IWM_UCODE_TLV_PAGING, UINT32_MAX);
    reject(fixture, fixture_size, -EFBIG);
    valid_image();
    uint32_t bad_section[] = {UINT32_MAX, 0};
    append(IWM_UCODE_TLV_SEC_RT, bad_section, sizeof(bad_section));
    reject(fixture, fixture_size, -EBADMSG);
    valid_image();
    for (uint32_t i = 0; i < IWL9000_FW_SECTION_MAX; ++i) {
        uint32_t section[] = {i * 4096, 0};
        append(IWM_UCODE_TLV_SEC_RT, section, sizeof(section));
    }
    reject(fixture, fixture_size, -EFBIG);
    valid_image();
    uint8_t commands[] = {1, 0, 2, 3};
    append(IWM_UCODE_TLV_CMD_VERSIONS, commands, sizeof(commands));
    reject(fixture, fixture_size, -EBADMSG);
    valid_image();
    size_t original = fixture_size;
    uint8_t unknown[] = {1, 2, 3};
    append(UINT32_MAX, unknown, sizeof(unknown));
    assert(!iwl9000_firmware_parse(fixture, fixture_size, &result));
    for (size_t size = original + 1; size < fixture_size; ++size)
        reject(fixture, size, -EBADMSG);
    paged_image();
    assert(!iwl9000_firmware_parse(fixture, fixture_size, &result));
    assert(result.images[0].paging_index == 4 && result.paging_size == 4096);
    uint32_t section[] = {0x400000, 0xabcdef01};
    append(IWM_UCODE_TLV_SEC_RT, section, sizeof(section));
    reject(fixture, fixture_size, -EBADMSG);
    valid_image();
    scalar(IWM_UCODE_TLV_PAGING, 4096);
    reject(fixture, fixture_size, -EBADMSG);
    valid_image();
    scalar(IWM_UCODE_TLV_SEC_RT, IWL9000_PAGING_SEPARATOR);
    reject(fixture, fixture_size, -EBADMSG);
    valid_image();
    scalar(IWM_UCODE_TLV_SEC_RT, IWL9000_CPU_SEPARATOR);
    scalar(IWM_UCODE_TLV_SEC_RT, IWL9000_CPU_SEPARATOR);
    reject(fixture, fixture_size, -EBADMSG);
    valid_image();
    for (unsigned i = 0; i < 16; ++i)
        append(IWM_UCODE_TLV_SEC_INIT, section, sizeof(section));
    reject(fixture, fixture_size, -EFBIG);
    valid_image();
    uint32_t calibration[] = {0, 1, 2};
    append(IWM_UCODE_TLV_DEF_CALIB, calibration, sizeof(calibration));
    append(IWM_UCODE_TLV_DEF_CALIB, calibration, sizeof(calibration));
    scalar(IWM_UCODE_TLV_N_SCAN_CHANNELS, 52);
    assert(!iwl9000_firmware_parse(fixture, fixture_size, &result));
    calibration[1] = 3;
    append(IWM_UCODE_TLV_DEF_CALIB, calibration, sizeof(calibration));
    reject(fixture, fixture_size, -EBADMSG);
    valid_image();
    uint32_t random_state = 0x94629000;
    for (unsigned iteration = 0; iteration < 20000; ++iteration) {
        random_state = random_state * 1664525u + 1013904223u;
        size_t index = random_state % fixture_size;
        uint8_t saved = fixture[index];
        fixture[index] ^= 1u << (random_state >> 29);
        int rc = iwl9000_firmware_parse(fixture, fixture_size, &result);
        if (rc) {
            struct iwl9000_firmware empty = {0};
            assert(!memcmp(&result, &empty, sizeof(result)));
        } else {
            assert(result.images[0].count <= IWL9000_FW_SECTION_MAX);
            assert(result.images[1].count <= IWL9000_FW_SECTION_MAX);
        }
        fixture[index] = saved;
    }
    if (argc == 2) real_image(argv[1]);
    puts("iwl9000 firmware: TLV bounds, features, versions and 20000 mutations passed");
    return 0;
}
