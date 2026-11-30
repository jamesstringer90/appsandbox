#import <Cocoa/Cocoa.h>
#include "../core/file_transfer.h"

uint32_t asb_mac_file_execute(const AsbFilesTarget *,NSString *,NSDictionary *,uint64_t,id *);
void asb_mac_open_file_explorer(NSWindow *,uint64_t);
