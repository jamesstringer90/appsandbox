#pragma once
#include "../core/file_transfer.h"
#include "WebView2.h"

BOOL asb_file_explorer_show(HWND,ICoreWebView2Environment *,const AsbFilesTarget *);
