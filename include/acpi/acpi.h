/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __ACPI_H__
#define __ACPI_H__
#include <acpi/actbl.h>
#include <acpi/actypes.h>
#include <acpi/acrestyp.h>
acpi_physical_address acpi_os_get_root_pointer(void);
void *acpi_os_map_memory(acpi_physical_address where, acpi_size length);
void acpi_os_unmap_memory(void *where, acpi_size length);
acpi_status acpi_get_sleep_type_data(u8 state, u8 *type_a, u8 *type_b);
acpi_status acpi_disable_all_gpes(void);
void acpi_os_wait_events_complete(void);
acpi_status acpi_leave_sleep_state_prep(u8 sleep_state);
acpi_status acpi_leave_sleep_state(u8 sleep_state);
acpi_status acpi_enter_sleep_state_prep(u8 sleep_state);
acpi_status acpi_enter_sleep_state(u8 sleep_state);
acpi_status acpi_reset(void);
#define AE_CTRL_TERMINATE 0x4003U
#define AE_OK 0x0000U
#define AE_ERROR 0x0001U
#define AE_NO_MEMORY 0x0004U
#define AE_NOT_FOUND 0x0005U
#define AE_NOT_EXIST 0x0006U
#define AE_ALREADY_EXISTS 0x0007U
#define AE_TYPE 0x0008U
#define AE_NULL_OBJECT 0x0009U
#define AE_BUFFER_OVERFLOW 0x000bU
#define AE_NOT_IMPLEMENTED 0x000eU
#define AE_SUPPORT 0x000fU
#define AE_LIMIT 0x0010U
#define AE_TIME 0x0011U
#define AE_BAD_PARAMETER 0x1001U
#define AE_BAD_DATA 0x1004U
#define AE_BAD_HEADER 0x2002U
#define ACPI_SUCCESS(status) ((status) == AE_OK)
#define ACPI_FAILURE(status) ((status) != AE_OK)
acpi_status acpi_get_table(char *signature, u32 instance, struct acpi_table_header **out);
acpi_status acpi_get_table_by_index(u32 index, struct acpi_table_header **out);
void acpi_put_table(struct acpi_table_header *table);
acpi_status acpi_get_handle(acpi_handle parent, acpi_string path, acpi_handle *out);
acpi_status acpi_get_parent(acpi_handle obj, acpi_handle *parent);
acpi_status acpi_evaluate_object(acpi_handle obj, acpi_string path, struct acpi_object_list *args,
                                 struct acpi_buffer *result);
acpi_status acpi_evaluate_object_typed(acpi_handle obj, acpi_string path, struct acpi_object_list *args,
                                       struct acpi_buffer *result, acpi_object_type type);
acpi_status acpi_install_address_space_handler(acpi_handle handle, acpi_adr_space_type space,
                                                acpi_adr_space_handler handler,
                                                acpi_adr_space_setup setup, void *context);
acpi_status acpi_remove_address_space_handler(acpi_handle handle, acpi_adr_space_type space,
                                               acpi_adr_space_handler handler);
acpi_status acpi_attach_data(acpi_handle handle, acpi_object_handler handler, void *data);
acpi_status acpi_get_data(acpi_handle handle, acpi_object_handler handler, void **data);
acpi_status acpi_detach_data(acpi_handle handle, acpi_object_handler handler);
acpi_status acpi_os_read_port(acpi_io_address address, u32 *value, u32 width);
acpi_status acpi_os_write_port(acpi_io_address address, u32 value, u32 width);
acpi_status acpi_read_port(acpi_io_address address, u32 *value, u32 width);
acpi_status acpi_write_port(acpi_io_address address, u32 value, u32 width);
acpi_status acpi_install_notify_handler(acpi_handle obj, u32 type, acpi_notify_handler handler, void *ctx);
acpi_status acpi_remove_notify_handler(acpi_handle obj, u32 type, acpi_notify_handler handler);
#define ACPI_FREE(ptr) kfree(ptr)
#endif
