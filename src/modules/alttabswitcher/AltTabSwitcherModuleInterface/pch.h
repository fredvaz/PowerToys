#pragma once

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <windowsx.h>   // GET_X_LPARAM / GET_Y_LPARAM
#include <shellapi.h>
#include <shobjidl.h>
#include <propsys.h>
#include <propkey.h>
#include <propvarutil.h>
#include <dwmapi.h>

#pragma comment(lib, "dwmapi.lib")

#include <string>
#include <vector>
#include <mutex>
#include <algorithm>
