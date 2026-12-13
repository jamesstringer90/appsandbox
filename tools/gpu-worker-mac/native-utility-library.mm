#include "native-utility-library.h"
#include <cstddef>

extern "C" const unsigned char asbNativeUtilityBytes[];
extern "C" const std::size_t asbNativeUtilitySize;

namespace asb {
id<MTLLibrary> newNativeUtilityLibrary(id<MTLDevice> device)
{
    if(!device)return nil;
    auto data=dispatch_data_create(asbNativeUtilityBytes,asbNativeUtilitySize,
        dispatch_get_global_queue(QOS_CLASS_DEFAULT,0),^{});
    if(!data)return nil;
    NSError *error=nil;
    auto library=[device newLibraryWithData:data error:&error];
    dispatch_release(data);
    if(!library)NSLog(@"App Sandbox Metal GPU utility library: %@",error);
    return library;
}
}
