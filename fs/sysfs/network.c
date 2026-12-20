/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <reliefnt/net_device.h>
#include <reliefnt/net_wlan.h>
#include <reliefnt/text_stream.h>
#include <linux/errno.h>
#include <linux/if.h>

/** @brief Visit a copied network attribute with no retained caller pointers.
 * @param visit Synchronous consumer. @param context Consumer data.
 * @param base Canonical directory. @param suffix Local attribute suffix.
 * @param type Generated node kind. @param value Numeric value or read errno.
 * @param text Optional text/link value. @return Consumer result.
 */
static int network_emit(sys_visit visit,void *context,const char *base,const char *suffix,
                         enum attribute type,uint64_t value,const char *text)
{
    char path[RELIEFOS_FS_PATH_LEN];
    struct text_stream stream={.buffer=path,.capacity=sizeof(path)-1};
    text_string(&stream,base);text_string(&stream,suffix);path[stream.written]=0;
    const struct sys_node node={.path=path,.attr=type,.value=value,.target=text};
    return visit(&node,context);
}

/** @brief Format the Linux colon-separated six-byte hardware address.
 * @param out Required 18-byte output. @param mac Borrowed six bytes.
 */
static void network_address(char out[18],const uint8_t mac[6])
{
    struct text_stream stream={.buffer=out,.capacity=17};
    for(unsigned i=0;i<6;++i) {
        if(i)text_string(&stream,":");
        text_hex(&stream,mac[i],2);
    }
    out[stream.written]=0;
}

/** @brief Avoid duplicate net directories for multiple ports on one PCI function.
 * @param ns Borrowed network. @param iface Current live interface.
 * @return True if an earlier live interface already emitted the same parent.
 */
static bool network_parent_emitted(struct net_namespace *ns,const struct net_interface *iface)
{
    for(uint32_t index=net_interface_next(ns,NET_IF_LOOPBACK);index && index<iface->index;
        index=net_interface_next(ns,index)) {
        const struct net_interface *earlier=net_interface_get(ns,index);
        if(earlier && earlier->device.present && earlier->device.bus==iface->device.bus &&
           earlier->device.slot==iface->device.slot && earlier->device.function==iface->device.function)
            return true;
    }
    return false;
}

/** @brief Publish network sysfs nodes with wireless identity and controlled-port state.
 * @param ns Borrowed network scope. @param visit Synchronous consumer.
 * @param context Consumer data. @return Zero or the visitor's error.
 */
int sysfs_network_walk(struct net_namespace *ns,sys_visit visit,void *context)
{
    int rc=network_emit(visit,context,"/sys/class/net","",A_DIR,0,NULL);
    if(!rc)rc=network_emit(visit,context,"/sys/devices/virtual/net","",A_DIR,0,NULL);
    if(rc)return rc;
    for(uint32_t index=net_interface_next(ns,0);index;index=net_interface_next(ns,index)) {
        const struct net_interface *iface=net_interface_get(ns,index);
        char devpath[NET_IF_DEVICE_PATH_LEN],name[NET_IF_NAME_LEN];
        if(!iface || net_interface_device_path(ns,index,devpath) ||
           !net_interface_name(ns,index,name))continue;
        char base[RELIEFOS_FS_PATH_LEN],alias[RELIEFOS_FS_PATH_LEN];
        struct text_stream text={.buffer=base,.capacity=sizeof(base)-1};
        text_string(&text,"/sys");text_string(&text,devpath);base[text.written]=0;
        if(iface->device.present && !network_parent_emitted(ns,iface)) {
            char parent[RELIEFOS_FS_PATH_LEN];
            size_t length=__builtin_strlen(base)-__builtin_strlen(name)-1;
            __builtin_memcpy(parent,base,length);parent[length]=0;
            if((rc=network_emit(visit,context,parent,"",A_DIR,0,NULL)))return rc;
        }
        text=(struct text_stream){.buffer=alias,.capacity=sizeof(alias)-1};
        text_string(&text,"/sys/class/net/");text_string(&text,name);alias[text.written]=0;
        char target[RELIEFOS_FS_PATH_LEN];
        text=(struct text_stream){.buffer=target,.capacity=sizeof(target)-1};
        text_string(&text,"../..");text_string(&text,devpath);target[text.written]=0;
        if((rc=network_emit(visit,context,alias,"",A_LINK,0,target)))return rc;
        char subsystem[48];
        text=(struct text_stream){.buffer=subsystem,.capacity=sizeof(subsystem)-1};
        for(const char *p=devpath;*p;++p)if(*p=='/')text_string(&text,"../");
        text_string(&text,"class/net");subsystem[text.written]=0;
        if((rc=network_emit(visit,context,base,"",A_DIR,0,NULL)) ||
           (rc=network_emit(visit,context,base,"/subsystem",A_LINK,0,subsystem)))return rc;
        if(iface->device.present &&
           (rc=network_emit(visit,context,base,"/device",A_LINK,0,"../..")))return rc;

        bool loopback=index==NET_IF_LOOPBACK;
        bool carrier=net_interface_carrier(ns,index);
        bool dormant=iface->up && iface->wlan && carrier && !iface->wlan->authorized;
        uint32_t flags=loopback ? IFF_LOOPBACK : IFF_BROADCAST|IFF_MULTICAST;
        if(iface->up)flags|=IFF_UP;
        if(iface->up && carrier && !dormant)flags|=IFF_RUNNING;
        if(dormant)flags|=0x20000u;
        if(carrier && (!loopback || iface->up))flags|=0x10000u;
        char flag_text[16],address[18],broadcast[18],event[96];
        text=(struct text_stream){.buffer=flag_text,.capacity=sizeof(flag_text)-1};
        text_string(&text,"0x");text_hex(&text,flags,flags>65535 ? 5 : 4);flag_text[text.written]=0;
        static const uint8_t zero[6],all[6]={255,255,255,255,255,255};
        network_address(address,loopback ? zero : iface->peer ? iface->mac : iface->device.mac);
        network_address(broadcast,loopback ? zero : all);
        text=(struct text_stream){.buffer=event,.capacity=sizeof(event)-1};
        text_string(&text,"INTERFACE=");text_string(&text,name);
        text_string(&text,"\nIFINDEX=");text_unsigned(&text,index);
        if(iface->wlan)text_string(&text,"\nDEVTYPE=wlan");
        event[text.written]=0;
        const char *operstate="down";
        if(iface->up)operstate=loopback ? "unknown" : dormant ? "dormant" : carrier ? "up" :
            iface->peer ? "lowerlayerdown" : "down";
        const struct {
            const char *suffix;
            enum attribute type;
            uint64_t value;
            const char *text;
        } attributes[]={
            {"/ifindex",A_BLOCK_NUMBER,index,NULL},
            {"/iflink",A_BLOCK_NUMBER,iface->peer ? iface->peer->index : index,NULL},
            {"/address",A_BLOCK_TEXT,0,address},
            {"/broadcast",A_BLOCK_TEXT,0,broadcast},
            {"/addr_len",A_BLOCK_NUMBER,6,NULL},
            {"/type",A_BLOCK_NUMBER,loopback ? 772 : 1,NULL},
            {"/mtu",A_BLOCK_NUMBER,net_interface_mtu(iface),NULL},
            {"/flags",A_BLOCK_TEXT,0,flag_text},
            {"/operstate",A_BLOCK_TEXT,0,operstate},
            {"/carrier",iface->up ? A_BLOCK_NUMBER : A_ERROR,iface->up ? carrier : EINVAL,NULL},
            {"/dormant",iface->up ? A_BLOCK_NUMBER : A_ERROR,iface->up ? dormant : EINVAL,NULL},
            {"/link_mode",A_BLOCK_NUMBER,0,NULL},
            {"/addr_assign_type",A_BLOCK_NUMBER,0,NULL},
            {"/name_assign_type",A_BLOCK_NUMBER,iface->name_assign_type,NULL},
            {"/tx_queue_len",A_BLOCK_NUMBER,1000,NULL},
            {"/netdev_group",A_BLOCK_NUMBER,0,NULL},
            {"/dev_port",A_BLOCK_NUMBER,0,NULL},
            {"/dev_id",A_BLOCK_TEXT,0,"0x0"},
            {"/uevent",A_BLOCK_TEXT,0,event},
        };
        for(unsigned i=0;i<sizeof(attributes)/sizeof(attributes[0]);++i) {
            rc=network_emit(visit,context,base,attributes[i].suffix,attributes[i].type,
                             attributes[i].value,attributes[i].text);
            if(rc)return rc;
        }
    }
    return 0;
}

/** @copydoc sysfs_network_key */
bool sysfs_network_key(const char *path)
{
    static const char class[]="/sys/class/net";
    if(!__builtin_strncmp(path,class,sizeof(class)-1) &&
       (!path[sizeof(class)-1] || path[sizeof(class)-1]=='/'))return true;
    if(__builtin_strncmp(path,"/sys/devices/",13))return false;
    for(const char *p=path+13;*p;++p)
        if(!__builtin_strncmp(p,"/net/",5))return true;
    return false;
}

/** @copydoc sysfs_network_uevent_key */
bool sysfs_network_uevent_key(const char *path)
{
    if(!sysfs_network_key(path))return false;
    size_t length=__builtin_strlen(path);
    return length>=7 && !__builtin_strcmp(path+length-7,"/uevent");
}

/** @copydoc sysfs_network_uevent */
int sysfs_network_uevent(void *instance,const char *path,const char *action,const char *uuid)
{
    struct net_namespace *ns=((struct sysfs_instance *)instance)->net_ns;
    uint32_t found=0;
    for(uint32_t index=net_interface_next(ns,0);index;index=net_interface_next(ns,index)) {
        char device[NET_IF_DEVICE_PATH_LEN];
        if(net_interface_device_path(ns,index,device))continue;
        size_t size=__builtin_strlen(device);
        if(!__builtin_strncmp(path,"/sys",4) && !__builtin_strncmp(path+4,device,size) &&
           !__builtin_strcmp(path+4+size,"/uevent")){found=index;break;}
    }
    if(!found)return -ENOENT;
    net_interface_uevent(ns,found,action,uuid);return 0;
}
