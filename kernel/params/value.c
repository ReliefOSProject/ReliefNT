/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <reliefnt/heap.h>
#include <linux/errno.h>

#include <linux/export.h>
#include <linux/spinlock.h>

#define PARAM_PAGE_BYTES 4096u

/** @brief Compare names using Linux dash/underscore equivalence.
 * @param left Terminated borrowed string.
 * @param right Terminated borrowed string.
 * @return Equality; no ownership or synchronization effects.
 */
bool parameter_name_equal(const char *left,const char *right)
{
    for(;;++left,++right) {
        char a=*left=='-' ? '_' : *left,b=*right=='-' ? '_' : *right;
        if(a!=b)return false;
        if(!a)return true;
    }
}
/** @brief Parse base-0 integers with one optional terminal newline.
 * @param value Borrowed terminated input.
 * @param bits Destination width, 8, 16, 32 or 64.
 * @param signed_type Whether a minus sign is valid.
 * @param result Required output, unchanged on error.
 * @return Zero or EINVAL/ERANGE; no locks, allocation or writes to the target.
 */
static int parameter_number(const char *value,unsigned bits,bool signed_type,uint64_t *result)
{
    if(!value || !*value)return -EINVAL;
    bool negative=*value=='-';
    if(*value=='-' || *value=='+')++value;
    if(!*value || *value=='\n')return -EINVAL;
    if(negative && !signed_type)return -ERANGE;
    unsigned base=10;
    if(value[0]=='0') {
        base=8;
        if(value[1]=='x' || value[1]=='X'){base=16;value+=2;if(!*value || *value=='\n')return -EINVAL;}
    }
    uint64_t limit=signed_type ? ((UINT64_C(1)<<(bits-1))-(negative ? 0u : 1u)) :
                   (bits==64 ? UINT64_MAX : (UINT64_C(1)<<bits)-1);
    uint64_t number=0;
    while(*value && !(*value=='\n' && !value[1])) {
        unsigned char c=(unsigned char)*value++;
        unsigned digit=c>='0' && c<='9' ? (unsigned)(c-'0') :
            c>='a' && c<='f' ? (unsigned)(c-'a'+10) :
            c>='A' && c<='F' ? (unsigned)(c-'A'+10) : 255u;
        if(digit>=base)return -EINVAL;
        if(digit>limit || number>(limit-digit)/base)return -ERANGE;
        number=number*base+digit;
    }
    *result=negative ? 0-number : number;return 0;
}
/** @brief Apply Linux kstrtobool's leading-byte/on/off grammar.
 * @param value Borrowed string, NULL denotes the bare true option.
 * @param out Required output, unchanged on error.
 * @return Zero or EINVAL; no allocation, locks or references.
 */
static int parameter_boolean(const char *value,bool *out)
{
    if(!value){*out=true;return 0;}
    switch(*value) {
    case '1':case 'y':case 'Y':case 't':case 'T':*out=true;return 0;
    case '0':case 'n':case 'N':case 'f':case 'F':*out=false;return 0;
    case 'o':case 'O':
        if(value[1]=='n' || value[1]=='N'){*out=true;return 0;}
        if(value[1]=='f' || value[1]=='F'){*out=false;return 0;}
    }
    return -EINVAL;
}
/** @brief Generate decimal digits without signed-minimum overflow.
 * @param out Caller-owned buffer with room for 21 bytes.
 * @param number Unsigned magnitude.
 * @param negative Whether to prepend a minus sign.
 * @return Byte length; no allocation or locks, buffer is not terminated.
 */
static size_t parameter_decimal(char *out,uint64_t number,bool negative)
{
    char reverse[20];size_t count=0,length=0;
    do{reverse[count++]=(char)('0'+number%10);number/=10;}while(number);
    if(negative)out[length++]='-';
    while(count)out[length++]=reverse[--count];
    return length;
}

/** @brief Format one scalar into a caller-provided buffer of at least 24 bytes. */
static int format_integer(char *buffer,uint64_t value,bool negative,bool hex)
{
    size_t n=0;
    if(hex) {
        if(value){buffer[n++]='0';buffer[n++]='x';}
        unsigned digits=8;
        while(digits>6 && !(value>>((digits-1)*4)))--digits;
        if(!value)digits=8;
        while(digits)buffer[n++]="0123456789abcdef"[(value>>(--digits*4))&15];
    } else n=parameter_decimal(buffer,negative ? 0-value : value,negative);
    buffer[n++]='\n';buffer[n]=0;
    return (int)n;
}

#define PARAM_OPS(kind, options, cleanup) \
    const struct kernel_param_ops param_ops_##kind={ \
        .flags=(options),.set=param_set_##kind,.get=param_get_##kind,.free=(cleanup) }; \
    EXPORT_SYMBOL(param_set_##kind); \
    EXPORT_SYMBOL(param_get_##kind); \
    EXPORT_SYMBOL(param_ops_##kind)

#define INTEGER_PARAM(kind, is_signed, hex) \
    int param_set_##kind(const char *value,const struct kernel_param *kp) \
    { \
        uint64_t number; \
        int rc=parameter_number(value,sizeof(__rn_param_type_##kind)*8,is_signed,&number); \
        if(!rc)*(__rn_param_type_##kind *)kp->arg=(__rn_param_type_##kind)number; \
        return rc; \
    } \
    int param_get_##kind(char *buffer,const struct kernel_param *kp) \
    { \
        uint64_t number=(uint64_t)*(const __rn_param_type_##kind *)kp->arg; \
        return format_integer(buffer,number,(is_signed) && (int64_t)number<0,hex); \
    } \
    PARAM_OPS(kind,0,NULL)
INTEGER_PARAM(byte,false,false);
INTEGER_PARAM(short,true,false);
INTEGER_PARAM(ushort,false,false);
INTEGER_PARAM(int,true,false);
INTEGER_PARAM(uint,false,false);
INTEGER_PARAM(hexint,false,true);
INTEGER_PARAM(long,true,false);
INTEGER_PARAM(ulong,false,false);
INTEGER_PARAM(ullong,false,false);

/** @brief Parse the optional boolean argument, with a bare name meaning true. */
int param_set_bool(const char *value,const struct kernel_param *kp)
{
    return parameter_boolean(value,kp->arg);
}

/** @brief Return the Linux boolean spelling and a trailing newline. */
int param_get_bool(char *buffer,const struct kernel_param *kp)
{
    buffer[0]=*(const bool *)kp->arg ? 'Y' : 'N';
    buffer[1]='\n';buffer[2]=0;
    return 2;
}
PARAM_OPS(bool,KERNEL_PARAM_OPS_FL_NOARG,NULL);

/* A slot may initially point at a module literal. Track only replacements,
 * by destination address, including elements hidden by a shorter array write. */
struct parameter_string {
    struct parameter_string *next;
    char **slot;
    char bytes[];
};
static DEFINE_SPINLOCK(string_lock);
static struct parameter_string *strings;

/** @brief Publish a new owned string or detach a slot during module teardown.
 * The caller serializes access to the slot. The lock protects the shared
 * allocation list. Heap operations run outside the critical section.
 */
static void replace_string(char **slot,struct parameter_string *fresh)
{
    uint64_t irq;
    spin_lock_irqsave(&string_lock,irq);
    struct parameter_string **link=&strings;
    while(*link && (*link)->slot!=slot)link=&(*link)->next;
    struct parameter_string *old=*link;
    if(old)*link=old->next;
    if(fresh) {
        fresh->slot=slot;fresh->next=strings;strings=fresh;
        *slot=fresh->bytes;
    } else if(old && *slot==old->bytes)*slot=NULL;
    spin_unlock_irqrestore(&string_lock,irq);
    kernel_free(old);
}

/** @brief Copy a charp parameter transactionally in task context. */
int param_set_charp(const char *value,const struct kernel_param *kp)
{
    if(!value)return -EINVAL;
    size_t n=0;
    while(value[n])if(++n>1024)return -ENOSPC;
    struct parameter_string *fresh=kernel_malloc(sizeof(*fresh)+n+1);
    if(!fresh)return -ENOMEM;
    __builtin_memcpy(fresh->bytes,value,n+1);
    replace_string(kp->arg,fresh);
    return 0;
}

/** @brief Release framework-owned storage after the last reader has drained. */
void param_free_charp(void *arg)
{
    replace_string(arg,NULL);
}
EXPORT_SYMBOL(param_free_charp);

/** @brief Bound sysfs formatting to one page, reserving a terminating NUL. */
static int format_string(char *buffer,const char *text,size_t limit)
{
    size_t n=0;
    if(!text)text="(null)";
    while(n<limit && n<PARAM_PAGE_BYTES-1 && text[n]){buffer[n]=text[n];++n;}
    if(n<PARAM_PAGE_BYTES-1)buffer[n++]='\n';
    buffer[n]=0;
    return (int)n;
}

/** @brief Read a retained string with Linux's unconditional newline suffix. */
int param_get_charp(char *buffer,const struct kernel_param *kp)
{
    return format_string(buffer,*(char *const *)kp->arg,SIZE_MAX);
}
PARAM_OPS(charp,0,param_free_charp);

/** @brief Replace a fixed buffer only if the new value and NUL fit. */
int param_set_copystring(const char *value,const struct kernel_param *kp)
{
    if(!value)return -EINVAL;
    size_t n=0;
    while(n<kp->str->maxlen && value[n])++n;
    if(n==kp->str->maxlen)return -ENOSPC;
    __builtin_memcpy(kp->str->string,value,n+1);
    return 0;
}
EXPORT_SYMBOL(param_set_copystring);

/** @brief Format a fixed string without reading beyond its descriptor. */
int param_get_string(char *buffer,const struct kernel_param *kp)
{
    return format_string(buffer,kp->str->string,kp->str->maxlen);
}
EXPORT_SYMBOL(param_get_string);
const struct kernel_param_ops param_ops_string={.set=param_set_copystring,.get=param_get_string};
EXPORT_SYMBOL(param_ops_string);

/** @brief Return the destination width for a known scalar operation table. */
size_t parameter_value_width(const struct kernel_param *kp)
{
    const struct kernel_param_ops *ops=kp->ops;
    if(ops==&param_ops_bool)return sizeof(bool);
    if(ops==&param_ops_byte)return sizeof(unsigned char);
    if(ops==&param_ops_short || ops==&param_ops_ushort)return sizeof(short);
    if(ops==&param_ops_int || ops==&param_ops_uint || ops==&param_ops_hexint)return sizeof(int);
    if(ops==&param_ops_long || ops==&param_ops_ulong)return sizeof(long);
    if(ops==&param_ops_ullong)return sizeof(unsigned long long);
    if(ops==&param_ops_charp)return sizeof(char *);
    return 0;
}

/** @brief Parse comma-separated values left to right, preserving a valid prefix
 * and its element count on error. The input may be a read-only string.
 */
static int param_array_set(const char *value,const struct kernel_param *kp)
{
    if(!value)return -EINVAL;
    const struct kparam_array *arr=kp->arr;
    struct kernel_param elem=*kp;
    elem.ops=arr->ops;
    size_t length=0;
    while(value[length])++length;
    char *copy=kernel_malloc(length+1);
    if(!copy)return -ENOMEM;
    __builtin_memcpy(copy,value,length+1);
    unsigned n=0;
    int rc=0;
    if(arr->num)*arr->num=0;
    for(char *part=copy;;) {
        if(n>=arr->max){rc=-EINVAL;break;}
        char *end=part;
        while(*end && *end!=',')++end;
        bool more=*end!=0;
        *end=0;
        elem.arg=(char *)arr->elem+(size_t)n*arr->elemsize;
        rc=elem.ops->set(part,&elem);
        if(rc)break;
        ++n;
        if(arr->num)*arr->num=n;
        if(!more)break;
        part=end+1;
    }
    kernel_free(copy);
    return rc;
}

/** @brief Join element values with commas and bound the complete result to
 * one sysfs page, even for an array of maximum-length string parameters.
 */
static int param_array_get(char *buffer,const struct kernel_param *kp)
{
    const struct kparam_array *arr=kp->arr;
    unsigned count=arr->num ? *arr->num : arr->max;
    if(count>arr->max)return -EINVAL;
    struct kernel_param elem=*kp;
    elem.ops=arr->ops;
    char scalar[24],*part=scalar;
    if(arr->ops==&param_ops_charp && !(part=kernel_malloc(PARAM_PAGE_BYTES)))return -ENOMEM;
    int off=0;
    for(unsigned i=0;i<count;++i) {
        elem.arg=(char *)arr->elem+(size_t)i*arr->elemsize;
        int len=elem.ops->get(part,&elem);
        if(len<=0){off=len ? len : -EINVAL;break;}
        if((unsigned)len>=PARAM_PAGE_BYTES-(unsigned)off){off=-ENOSPC;break;}
        if(off)buffer[off-1]=',';
        __builtin_memcpy(buffer+off,part,(size_t)len);
        off+=len;
    }
    if(part!=scalar)kernel_free(part);
    if(off>=0)buffer[off]=0;
    return off;
}

/** @brief Free all owned slots including the tail of a shortened array. */
static void param_array_free(void *arg)
{
    const struct kparam_array *arr=arg;
    if(arr->ops->free)
        for(unsigned i=0;i<arr->max;++i)
            arr->ops->free((char *)arr->elem+(size_t)i*arr->elemsize);
}
const struct kernel_param_ops param_array_ops={
    .set=param_array_set,.get=param_array_get,.free=param_array_free,
};
EXPORT_SYMBOL(param_array_ops);

/** @brief Dispatch an already validated parameter under execution ownership. */
int parameter_value_set(struct parameter_values *values,const struct kernel_param *kp,const char *value)
{
    if(!values || !kp || !kp->ops)return -EINVAL;
    if(!kp->ops->set)return -EPERM;
    if(!value && !(kp->ops->flags&KERNEL_PARAM_OPS_FL_NOARG))return -EINVAL;
    return kp->ops->set(value,kp);
}

/** @brief Format a retained parameter and copy the requested byte window.
 * @return Zero or negative errno. The caller holds the module through get().
 */
int parameter_value_read(const struct kernel_param *kp,uint64_t offset,void *buffer,uint32_t capacity,uint32_t *written)
{
    if(!written)return -EINVAL;
    *written=0;
    if(!kp || !kp->ops || (!buffer && capacity))return -EINVAL;
    if(!kp->ops->get)return -EPERM;
    if(!capacity || offset>=PARAM_PAGE_BYTES)return 0;
    char scalar[24],*text=scalar;
    if((!parameter_value_width(kp) || kp->ops==&param_ops_charp) &&
       !(text=kernel_malloc(PARAM_PAGE_BYTES)))return -ENOMEM;
    int size=kp->ops->get(text,kp);
    if(size>=(int)PARAM_PAGE_BYTES)size=-EOVERFLOW;
    if(size>0 && offset<(unsigned)size) {
        uint32_t length=(uint32_t)size-(uint32_t)offset;
        *written=capacity<length ? capacity : length;
        __builtin_memcpy(buffer,text+offset,*written);
    }
    if(text!=scalar)kernel_free(text);
    return size<0 ? size : 0;
}

/** @brief Release retained arguments while the owner's code is still mapped. */
void parameter_values_release(struct parameter_values *values)
{
    if(!values)return;
    while(values->count) {
        const struct kernel_param *kp=&values->records[--values->count];
        if(kp->ops->free)kp->ops->free(kp->arg);
    }
    values->records=NULL;
}
