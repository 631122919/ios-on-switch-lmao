// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#import <Foundation/Foundation.h>

#include <objc/runtime.h>
#include <stdlib.h>
#include <string.h>

struct SwitchObjCMethodSpec {
    const char *selectorName;
    const char *expectedRet;
    const char *const *expectedArgs;
    unsigned argCount;
    IMP replacement;
    IMP *originalOut;
    BOOL *hookedFlag;
    const char *domain;
    const char *label;
};

static inline NSError *switch_objc_hook_error(const char *domain, NSString *reason)
{
    return [NSError errorWithDomain:@(domain) code:1 userInfo:@{NSLocalizedDescriptionKey : reason}];
}

static inline BOOL switch_objc_is_own_method(Class cls, Method method, SEL selector)
{
    Class superclass = class_getSuperclass(cls);
    return !superclass || method != class_getInstanceMethod(superclass, selector);
}

static inline BOOL switch_objc_type_is_bool(const char *type)
{
    return type && (!strcmp(type, "B") || !strcmp(type, "c"));
}

static inline BOOL switch_objc_type_is_integer(const char *type)
{
    return type && (!strcmp(type, "q") || !strcmp(type, "Q") || !strcmp(type, "l") || !strcmp(type, "L"));
}

static inline BOOL switch_objc_type_is_cf_or_obj(const char *type)
{
    return type && (!strcmp(type, "@") || !strcmp(type, "^v") || !strcmp(type, "r^v") || !strncmp(type, "^{__CF", 6));
}

static inline BOOL switch_objc_type_matches(const char *actual, const char *expected)
{
    if (!actual)
        return NO;
    if (!strcmp(expected, "BOOL"))
        return switch_objc_type_is_bool(actual);
    if (!strcmp(expected, "INT"))
        return switch_objc_type_is_integer(actual);
    if (!strcmp(expected, "CFOBJ"))
        return switch_objc_type_is_cf_or_obj(actual);
    return !strcmp(actual, expected);
}

static inline BOOL switch_objc_matches_signature(Method method, const char *expectedRet,
                                                 const char *const *expectedArgs, unsigned argCount)
{
    if (method_getNumberOfArguments(method) != argCount)
        return NO;
    char *ret = method_copyReturnType(method);
    BOOL ok = switch_objc_type_matches(ret, expectedRet);
    free(ret);
    for (unsigned i = 0; ok && i < argCount; ++i) {
        char *arg = method_copyArgumentType(method, i);
        ok = switch_objc_type_matches(arg, expectedArgs[i]);
        free(arg);
    }
    return ok;
}

static inline BOOL switch_objc_replace_method(Class target, const SwitchObjCMethodSpec &spec, NSError **error)
{
    if (*spec.hookedFlag)
        return YES;
    SEL selector = sel_registerName(spec.selectorName);
    Method method = class_getInstanceMethod(target, selector);
    if (!method || !switch_objc_is_own_method(target, method, selector))
        return YES;
    if (!switch_objc_matches_signature(method, spec.expectedRet, spec.expectedArgs, spec.argCount)) {
        if (error) {
            *error = switch_objc_hook_error(spec.domain, [NSString stringWithFormat:@"Unexpected %s ABI", spec.label]);
        }
        return NO;
    }
    if (spec.originalOut)
        *spec.originalOut = method_getImplementation(method);
    class_replaceMethod(target, selector, spec.replacement, method_getTypeEncoding(method));
    *spec.hookedFlag = YES;
    return YES;
}
