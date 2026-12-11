/* SPDX-License-Identifier: Apache-2.0 */
#include "../../fs/initramfs/archive.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/errno.h>
#include <linux/limits.h>
/* Drive the production parser at arbitrary chunk boundaries. */
struct probe_visitor {
    int (*visit)(void *, const struct initramfs_entry *, const uint8_t *);
    void *context;
    uint8_t data[128];
};
static int probe_start(void *opaque, const struct initramfs_entry *entry)
{
    struct probe_visitor *probe = opaque;
    return entry ? 0 : probe->visit(probe->context, NULL, NULL);
}
static int probe_data(void *opaque, uint32_t offset, const uint8_t *bytes, uint32_t size)
{
    struct probe_visitor *probe = opaque;
    assert(offset + size <= sizeof(probe->data));
    memcpy(probe->data + offset, bytes, size);
    return 0;
}
static int probe_end(void *opaque, const struct initramfs_entry *entry)
{
    struct probe_visitor *probe = opaque;
    return probe->visit(probe->context, entry, probe->data);
}
static int scan(const void *image, size_t length,
                int (*visit)(void *, const struct initramfs_entry *, const uint8_t *), void *context)
{
    if (!image && length) return -EINVAL;
    const struct initramfs_visitor visitor = {probe_start, probe_data, probe_end};
    struct probe_visitor probe = {.visit = visit, .context = context};
    struct initramfs_parser parser = {.visitor = visit ? &visitor : NULL, .context = &probe};
    const uint8_t *input = image;
    while (length) {
        size_t chunk = length > 79 ? 79 : length;
        int rc = initramfs_feed(&parser, input, &chunk, false);
        if (rc) return rc;
        input += chunk;
        length -= chunk;
    }
    return parser.state == INITRAMFS_PADDING ? 0 : -ENOEXEC;
}
static unsigned entries,trailers,gnu_entries,gnu_hard_data;
static int stop_at;
static void hex(char *at,uint32_t value)
{static const char digits[]="0123456789abcdef";for(unsigned i=0;i<8;++i)at[7-i]=digits[(value>>(i*4))&15];}
static size_t append(unsigned char *out,const char *name,uint32_t mode,const void *data,uint32_t bytes,bool crc)
{
    size_t names=strlen(name)+1,start=110+names,data_at=(start+3)&~3ul,total=(data_at+bytes+3)&~3ul;
    memset(out,0,total);memset(out,'0',110);memcpy(out,crc ? "070702" : "070701",6);
    hex((char *)out+6,123);hex((char *)out+14,mode);hex((char *)out+22,42);hex((char *)out+30,43);
    hex((char *)out+38,2);hex((char *)out+46,888);hex((char *)out+54,bytes);hex((char *)out+94,names);
    memcpy(out+110,name,names);if(bytes)memcpy(out+data_at,data,bytes);
    uint32_t sum=0;for(uint32_t i=0;i<bytes;++i)sum+=((const unsigned char *)data)[i];
    if(crc)hex((char *)out+102,sum);return total;
}
/** @brief Add Linux newc filename NUL padding while retaining data and checksum. */
static size_t append_padded(unsigned char *out, const char *name, uint32_t names,
                            uint32_t mode, const void *data, uint32_t bytes, bool crc)
{
    size_t original_names = strlen(name) + 1;
    assert(names >= original_names);
    append(out, name, mode, data, bytes, crc);
    size_t original_data = (110 + original_names + 3) & ~(size_t)3;
    size_t padded_data = (110 + (size_t)names + 3) & ~(size_t)3;
    memmove(out + padded_data, out + original_data, bytes);
    memset(out + 110 + original_names, 0, padded_data - 110 - original_names);
    hex((char *)out + 94, names);
    size_t end = padded_data + bytes;
    size_t total = (end + 3) & ~(size_t)3;
    memset(out + end, 0, total - end);
    return total;
}
static int visit(void *context,const struct initramfs_entry *entry,const uint8_t *data)
{
    assert(context==&entries);if(!entry){++trailers;return 0;}
    ++entries;if(stop_at && entries==(unsigned)stop_at)return -EAGAIN;
    assert(entry->inode==123 && entry->uid==42 && entry->gid==43 && entry->mtime==888 && entry->links==2);
    assert(!strcmp(entry->name,"sample") && entry->name_length==6 && entry->mode==0100640 &&
        entry->size==6 && !memcmp(data,"hello\n",6));return 0;
}
static int visit_gnu(void *context,const struct initramfs_entry *entry,const uint8_t *data)
{
    (void)context;if(!entry){++trailers;return 0;}++gnu_entries;
    if(!strcmp(entry->name,"sample") || !strcmp(entry->name,"hard")) {
        assert(entry->links==2 && (entry->mode&0777)==0640);
        if(entry->size){assert(entry->size==6 && !memcmp(data,"hello\n",6));++gnu_hard_data;}
    } else if(!strcmp(entry->name,"alias"))assert(entry->size==6 && !memcmp(data,"sample",6));
    else if(!strcmp(entry->name,"dir/中文"))assert(entry->size==4 && !memcmp(data,"utf8",4));
    else assert(!strcmp(entry->name,"dir") && !entry->size && (entry->mode&0170000)==0040000);
    return 0;
}
int main(int argc,char **argv)
{
    assert(argc==2);unsigned char image[8192],invalid[8192];
    size_t size=append(image,"sample",0100640,"hello\n",6,false);
    assert(!scan(image,size,visit,&entries) && entries==1 && !trailers);
    assert(!scan(image,size,NULL,NULL));
    for(size_t length=1;length<110;++length)assert(scan(image,length,NULL,NULL)==-ENOEXEC);
    assert(!scan(NULL,0,NULL,NULL));assert(scan(NULL,1,NULL,NULL)==-EINVAL);
    memcpy(invalid,image,size);invalid[6]='q';assert(scan(invalid,size,NULL,NULL)==-ENOEXEC);
    memcpy(invalid,image,size);hex((char *)invalid+94,0);assert(scan(invalid,size,NULL,NULL)==-ENOEXEC);
    memcpy(invalid,image,size);invalid[116]='x';assert(scan(invalid,size,NULL,NULL)==-ENOEXEC);
    memcpy(invalid,image,size);hex((char *)invalid+54,UINT32_MAX);assert(scan(invalid,size,NULL,NULL)==-ENOEXEC);
    size_t crc_size=append(invalid,"sample",0100640,"hello\n",6,true);
    assert(!scan(invalid,crc_size,NULL,NULL));invalid[120]^=1;
    assert(scan(invalid,crc_size,NULL,NULL)==-EBADMSG);
    size_t bad=append(invalid,"dir",0040755,"x",1,false);assert(scan(invalid,bad,NULL,NULL)==-ENOEXEC);
    bad=append(invalid,"link",0120777,NULL,0,false);assert(scan(invalid,bad,NULL,NULL)==-ENOEXEC);
    entries=0;stop_at=1;assert(scan(image,size,visit,&entries)==-EAGAIN && entries==1);stop_at=0;
    size_t total=size+append(image+size,"TRAILER!!!",0,NULL,0,false);
    image[total++]=0;image[total++]=0;image[total++]=0;
    size_t next=total+1;
    size_t member=append(image+next,"sample",0100640,"hello\n",6,true);
    memcpy(invalid,image,total);
    memcpy(invalid+total,image+next,member);
    assert(scan(invalid,total+member,NULL,NULL)==-ENOEXEC);
    image[total++]=0;
    total+=member;
    entries=trailers=0;assert(!scan(image,total,visit,&entries) && entries==2 && trailers==1);
    /* dracut-cpio aligns file data with extra NULs inside c_namesize. */
    size_t padded = append_padded(image, "sample", 4096 - 110,
                                  0100640, "hello\n", 6, false);
    entries = trailers = 0;
    assert(!scan(image, padded, visit, &entries) && entries == 1);
    image[117] = 'x';
    assert(scan(image, padded, NULL, NULL) == -ENOEXEC);
    padded = append_padded(image, "sample", LINUX_PATH_MAX,
                           0100640, "hello\n", 6, true);
    entries = 0;
    assert(!scan(image, padded, visit, &entries) && entries == 1);
    padded = append_padded(image, "sample", LINUX_PATH_MAX + 1,
                           0100640, "hello\n", 6, false);
    assert(scan(image, padded, NULL, NULL) == -ENOEXEC);
    total = append_padded(image, "TRAILER!!!", 64, 0, NULL, 0, false);
    total += append_padded(image + total, "sample", 128,
                            0100640, "hello\n", 6, true);
    entries = trailers = 0;
    assert(!scan(image, total, visit, &entries) && entries == 1 && trailers == 1);
    unsigned char gzip[]={0x1f,0x8b,0x08,0};assert(scan(gzip,sizeof(gzip),NULL,NULL)==-ENOEXEC);
    FILE *file=fopen(argv[1],"rb");assert(file && !fseek(file,0,SEEK_END));long length=ftell(file);
    assert(length>0 && !fseek(file,0,SEEK_SET));unsigned char *gnu=malloc(length);assert(gnu);
    assert(fread(gnu,1,length,file)==(size_t)length && !fclose(file));
    trailers=0;assert(!scan(gnu,length,visit_gnu,NULL) && gnu_entries==5 && gnu_hard_data==1 && trailers==1);free(gnu);
    puts("PASS actual newc decoder: bounds/hex/NUL/type/CRC, padded names/trailers, PATH_MAX, concatenation, callback errors and independent GNU UTF8/hardlinks");
}
