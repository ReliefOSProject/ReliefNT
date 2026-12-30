/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"

/** @brief Validate destination alignment, section bounds and initial charp
 * literals without executing any operation supplied by the module.
 */
static bool scalar_storage(const struct module_layout *layout,const struct kernel_param_ops *ops,
                           void *data,size_t count,size_t width)
{
    if(!width || !count || (uintptr_t)data%width || count>SIZE_MAX/width ||
       !module_layout_contains(layout,(uintptr_t)data,count*width,MODULE_ELF_WRITE))return false;
    if(ops==&param_ops_charp) {
        for(size_t i=0;i<count;++i) {
            const char *text=((char **)data)[i];
            if(text && !module_layout_string(layout,text))return false;
        }
    }
    return true;
}

/** @brief Require complete array descriptors and writable count/element ranges. */
static bool array_storage(const struct module_layout *layout,const struct kparam_array *arr)
{
    if((uintptr_t)arr%_Alignof(struct kparam_array) ||
       !module_layout_contains(layout,(uintptr_t)arr,sizeof(*arr),0))return false;
    if(arr->num && ((uintptr_t)arr->num%_Alignof(unsigned int) ||
       !module_layout_contains(layout,(uintptr_t)arr->num,sizeof(*arr->num),MODULE_ELF_WRITE) ||
       *arr->num>arr->max))return false;
    struct kernel_param element={.ops=arr->ops};
    size_t width=parameter_value_width(&element);
    return width==arr->elemsize && scalar_storage(layout,arr->ops,arr->elem,arr->max,width);
}

/** @brief Accept kernel scalar/array/string operations and module-local
 * callbacks whose complete table and executable entry points are mapped.
 */
static bool parameter_storage(const struct module_layout *layout,const struct kernel_param *kp)
{
    size_t width=parameter_value_width(kp);
    if(width)return scalar_storage(layout,kp->ops,kp->arg,1,width);
    if(kp->ops==&param_array_ops)return array_storage(layout,kp->arr);
    if(kp->ops==&param_ops_string) {
        const struct kparam_string *str=kp->str;
        if((uintptr_t)str%_Alignof(struct kparam_string) ||
           !module_layout_contains(layout,(uintptr_t)str,sizeof(*str),0) || !str->maxlen ||
           !module_layout_contains(layout,(uintptr_t)str->string,str->maxlen,MODULE_ELF_WRITE))return false;
        for(unsigned i=0;i<str->maxlen;++i)if(!str->string[i])return true;
        return false;
    }
    const struct kernel_param_ops *ops=kp->ops;
    return !((uintptr_t)ops%_Alignof(struct kernel_param_ops)) &&
        module_layout_contains(layout,(uintptr_t)ops,sizeof(*ops),0) &&
        !(ops->flags&~KERNEL_PARAM_OPS_FL_NOARG) &&
        (!kp->arg || module_layout_contains(layout,(uintptr_t)kp->arg,1,0)) &&
        (!ops->set || module_layout_contains(layout,(uintptr_t)ops->set,1,MODULE_ELF_EXEC)) &&
        (!ops->get || module_layout_contains(layout,(uintptr_t)ops->get,1,MODULE_ELF_EXEC)) &&
        (!ops->free || module_layout_contains(layout,(uintptr_t)ops->free,1,MODULE_ELF_EXEC));
}

/** @brief Validate every relocated parameter before publishing its storage.
 * @param view Checked ELF matching the private runtime layout.
 * @param runtime Unpublished runtime receiving a borrowed descriptor table.
 * @param arguments Borrowed terminated module arguments, nullable.
 * @return Zero or negative errno. All names, initial strings and value widths
 * are checked even when no arguments were supplied. Caller owns rollback of
 * replacement strings; setters run after sealing with no registry lock.
 */
int module_parameters_prepare(const struct module_elf *view,struct module_runtime *runtime,const char *arguments)
{
    size_t bytes=0;
    const struct kernel_param *parameters=module_layout_named(view,&runtime->layout,"__param",&bytes);
    if(bytes%sizeof(*parameters) || (bytes && (uintptr_t)parameters%_Alignof(struct kernel_param)))return -ENOEXEC;
    size_t count=bytes/sizeof(*parameters);
    for(size_t i=0;i<count;++i) {
        const struct kernel_param *parameter=&parameters[i];
        if(!module_layout_string(&runtime->layout,parameter->name) || !*parameter->name ||
           parameter->perm&~0666u || parameter->perm&0002u)return -ENOEXEC;
        size_t length=0;
        while(parameter->name[length]) {
            char c=parameter->name[length++];
            if(c=='/' || c=='.' || length>=MODULE_PARAMETER_NAME_LEN)return -ENOEXEC;
        }
        if(parameter->mod!=runtime->owner || parameter->flags ||
           !parameter_storage(&runtime->layout,parameter))return -ENOEXEC;
        for(size_t j=0;j<i;++j)
            if(parameter_name_equal(parameter->name,parameters[j].name))return -ENOEXEC;
    }
    runtime->parameters.records=parameters;runtime->parameters.count=count;
    return parameter_arguments(&runtime->parameters,arguments,false);
}
