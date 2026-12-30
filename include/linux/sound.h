/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_SOUND_H
#define _LINUX_SOUND_H
#include <linux/major.h>
struct device;
struct file_operations;
int register_sound_special(const struct file_operations *fops, int unit);
int register_sound_special_device(const struct file_operations *fops, int unit, struct device *dev);
int register_sound_mixer(const struct file_operations *fops, int dev);
int register_sound_dsp(const struct file_operations *fops, int dev);
void unregister_sound_special(int unit);
void unregister_sound_mixer(int unit);
void unregister_sound_dsp(int unit);
#endif
