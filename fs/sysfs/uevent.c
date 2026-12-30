/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <reliefnt/netlink.h>
#include <linux/errno.h>

/** @brief Decode one action and optional RFC 4122 UUID from a sysfs store.
 * @param buffer Validated bytes. @param length Byte count.
 * @param action Receives a validated kobject action.
 * @param uuid Receives the synthetic UUID, or 0 for an ordinary trigger.
 * @return Zero or EINVAL with no event emitted. No allocation.
 */
static int sysfs_parse_uevent(const void *buffer,uint32_t length,char action[8],char uuid[37])
{
    const char *bytes=buffer;
    if(length && bytes[length-1]=='\n')--length;
    uint32_t split=0;
    while(split<length && bytes[split]!=' ') {
        if(!bytes[split])return -EINVAL;
        ++split;
    }
    if(!split || split>=8)return -EINVAL;
    __builtin_memcpy(action,bytes,split);action[split]=0;
    static const char *const actions[]={"add","remove","change","move","online","offline","bind","unbind"};
    bool valid=false;
    for(unsigned i=0;i<sizeof(actions)/sizeof(actions[0]);++i)
        if(!__builtin_strcmp(action,actions[i]))valid=true;
    if(!valid)return -EINVAL;
    if(split==length){uuid[0]='0';uuid[1]=0;return 0;}
    if(length-split-1!=36)return -EINVAL;
    for(unsigned i=0;i<36;++i) {
        char c=bytes[split+1+i];
        if(i==8 || i==13 || i==18 || i==23) { if(c!='-')return -EINVAL; }
        else if(!((c>='0' && c<='9') || (c>='a' && c<='f') || (c>='A' && c<='F')))return -EINVAL;
        uuid[i]=c;
    }
    uuid[36]=0;return 0;
}

/** @brief Copy a device's live subsystem and NUL-separated event properties.
 * @param instance Borrowed sysfs view. @param path Canonical uevent key.
 * @param uuid Validated synthetic UUID or 0. @param action Validated action.
 * @return Zero or negative lookup/size errno with no event on failure.
 * Execution ownership stabilizes inventory. Stack buffers never escape.
 */
static int sysfs_device_uevent(void *instance,const char *path,const char *uuid,const char *action)
{
    char sibling[RELIEFOS_FS_PATH_LEN],subsystem[RELIEFOS_FS_PATH_LEN];
    size_t size=__builtin_strlen(path);
    if(size+sizeof("subsystem")-sizeof("uevent")>=sizeof(sibling))return -ENAMETOOLONG;
    __builtin_memcpy(sibling,path,size-6);
    __builtin_memcpy(sibling+size-6,"subsystem",sizeof("subsystem"));
    int rc=sysfs_readlink_instance(instance,sibling,subsystem,sizeof(subsystem)-1);
    if(rc<0)return rc;
    if((uint32_t)rc>=sizeof(subsystem)-1)return -E2BIG;
    subsystem[rc]=0;
    const char *name=subsystem;
    for(const char *p=subsystem;*p;++p)if(*p=='/')name=p+1;
    if(!*name)return -EINVAL;

    char properties[512];
    uint32_t count=0,capacity=sizeof(properties)-sizeof("SYNTH_UUID=")-37;
    rc=sysfs_read_instance(instance,path,0,properties,capacity,&count);
    if(rc)return rc;
    if(count==capacity)return -E2BIG;
    for(uint32_t i=0;i<count;++i)if(properties[i]=='\n')properties[i]=0;
    if(count && properties[count-1])properties[count++]=0;
    __builtin_memcpy(properties+count,"SYNTH_UUID=",sizeof("SYNTH_UUID=")-1);
    count+=sizeof("SYNTH_UUID=")-1;
    size_t uuid_size=__builtin_strlen(uuid)+1;
    __builtin_memcpy(properties+count,uuid,uuid_size);
    count+=(uint32_t)uuid_size;
    sibling[size-7]=0;
    netlink_uevent_device(action,sibling+4,name,properties,count);
    return 0;
}

/** @copydoc sysfs_write_instance */
int sysfs_write_instance(void *instance,const char *path,uint64_t offset,
                          const void *buffer,uint32_t length,uint32_t *written)
{
    *written=0;
    struct kernfs_node *kn = sysfs_find_node(path);
    if (kn) {
        struct kernfs_open_file of = {.kn = kn};
        int rc = sysfs_node_write(&of, offset, buffer, length, written);
        kernfs_put(kn);
        return rc;
    }
    if(!sysfs_uevent_key(path))
        return sysfs_parameter_write(path,offset,buffer,length,written);
    char action[8],uuid[37];
    int rc=sysfs_parse_uevent(buffer,length,action,uuid);
    if(rc)return rc;
    rc=sysfs_network_uevent_key(path) ? sysfs_network_uevent(instance,path,action,uuid) :
        sysfs_device_uevent(instance,path,uuid,action);
    if(!rc)*written=length;
    return rc;
}
