/* SPDX-License-Identifier: MIT */
/* Read-only PnP/service evidence for WinPE without functioning input.
 * Optional output is restricted to the existing, exact Aurora media marker. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cfgmgr32.h>
#include <winsvc.h>

static WCHAR text[4096];
static unsigned nodes, spi_count, spi_started, hid_count, spi_problem;
static unsigned vhf_count, vhf_started, vhf_problem, hid_total, hid_started, hid_problem;
static CONFIGRET enum_result;
static HFONT font;
void *memset(void *d,int c,size_t n){volatile unsigned char *p=d;while(n--)*p++=(unsigned char)c;return d;}
void *memcpy(void *d,const void *s,size_t n){volatile unsigned char *p=d;const unsigned char *q=s;while(n--)*p++=*q++;return d;}
static int prefix(const WCHAR *s,const WCHAR *p){while(*p)if(*p++!=*s++)return 0;return 1;}
static void walk(DEVINST node,unsigned depth,int under_spi) {
    int parent_spi=under_spi;
    if(depth>64||nodes++>=4096)return;
    WCHAR id[MAX_DEVICE_ID_LEN]; ULONG status=0,problem=0; DEVINST child,sibling;
    CONFIGRET rc=CM_Get_Device_IDW(node,id,MAX_DEVICE_ID_LEN,0);
    if(rc==CR_SUCCESS) {
        int spi=prefix(id,L"ACPI\\NTAS0001\\"),vhf=prefix(id,L"VHF\\"),hid=prefix(id,L"HID\\");
        if(spi||vhf||hid) {
            rc=CM_Get_DevNode_Status(&status,&problem,node,0);
            if(rc!=CR_SUCCESS)enum_result=rc;
            if(spi){spi_count++;under_spi=1;spi_started+=(status&DN_STARTED)!=0;spi_problem=problem;}
            if(vhf){vhf_count++;vhf_started+=(status&DN_STARTED)!=0;vhf_problem=problem;}
            if(hid){hid_total++;hid_started+=(status&DN_STARTED)!=0;hid_problem=problem;if(under_spi)hid_count++;}
        }
    } else enum_result=rc;
    if(CM_Get_Child(&child,node,0)==CR_SUCCESS)walk(child,depth+1,under_spi);
    if(CM_Get_Sibling(&sibling,node,0)==CR_SUCCESS)walk(sibling,depth,parent_spi);
}
static DWORD service(const WCHAR *name) {
    DWORD state=0xffffffff,size; SERVICE_STATUS_PROCESS s;
    SC_HANDLE scm=OpenSCManagerW(0,0,SC_MANAGER_CONNECT);if(!scm)return state;
    SC_HANDLE h=OpenServiceW(scm,name,SERVICE_QUERY_STATUS);
    if(h){if(QueryServiceStatusEx(h,SC_STATUS_PROCESS_INFO,(BYTE*)&s,sizeof(s),&size))state=s.dwCurrentState;CloseServiceHandle(h);}
    CloseServiceHandle(scm);return state;
}
static void save(void) {
    static const char marker[]="Aurora j314s Windows 11 Pro ARM64 installer\n";
    for(WCHAR drive=L'C';drive<=L'Z';drive++) {
        WCHAR path[]=L"C:\\AURORA-J314S-INSTALLER.TAG";path[0]=drive;
        HANDLE h=CreateFileW(path,GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,0,OPEN_EXISTING,0,0);
        if(h==INVALID_HANDLE_VALUE)continue;
        char data[sizeof(marker)];DWORD got=0;BOOL ok=ReadFile(h,data,sizeof(data),&got,0);CloseHandle(h);
        unsigned i=0;if(!ok||got!=sizeof(marker)-1)continue;
        while(i<got&&data[i]==marker[i])i++;if(i!=got)continue;
        WCHAR out[]=L"C:\\Aurora-input-status.txt";out[0]=drive;
        h=CreateFileW(out,GENERIC_WRITE,FILE_SHARE_READ,0,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,0);
        if(h==INVALID_HANDLE_VALUE)continue;
        static char utf8[8192];int n=WideCharToMultiByte(CP_UTF8,0,text,-1,utf8,sizeof(utf8),0,0);
        if(n>0)WriteFile(h,utf8,(DWORD)n-1,&got,0);CloseHandle(h);
        const WCHAR *logs[]={L"X:\\Windows\\INF\\setupapi.dev.log",L"X:\\Windows\\System32\\wpeinit.log"};
        WCHAR dst1[]=L"C:\\Aurora-setupapi.dev.log",dst2[]=L"C:\\Aurora-wpeinit.log";dst1[0]=dst2[0]=drive;
        CopyFileW(logs[0],dst1,FALSE);CopyFileW(logs[1],dst2,FALSE);
    }
}
static void refresh(void) {
    DEVINST root;nodes=spi_count=spi_started=hid_count=spi_problem=0;
    vhf_count=vhf_started=vhf_problem=hid_total=hid_started=hid_problem=0;
    enum_result=CM_Locate_DevNodeW(&root,0,CM_LOCATE_DEVNODE_NORMAL);
    if(enum_result==CR_SUCCESS)walk(root,0,0);
    wsprintfW(text,L"AURORA INPUT STATUS v20\r\n\r\n"
        L"SPI count/started/problem: %u / %u / %u\r\n"
        L"VHF count/started/problem: %u / %u / %u\r\n"
        L"HID count/started/problem: %u / %u / %u\r\n"
        L"HID below SPI: %u   CM result: %u\r\n\r\n"
        L"Services: 4=running, 1=stopped, -1=error\r\n"
        L"AppleSpi3Diag: %d   VHF: %d\r\n"
        L"MsHidKmdf: %d   kbdhid: %d\r\n"
        L"Wdf01000: %d   AppleNvmeSart3: %d\r\n\r\n"
        L"Problem: 10=init, 12=resources,\r\n"
        L"28=no driver, 31=load, 52=signature.\r\n"
        L"Updates automatically; photograph if stuck.\r\n"
        L"Logs saved to Aurora media if accessible.\r\n"
        L"Setup remains open behind this window.",
        spi_count,spi_started,spi_problem,vhf_count,vhf_started,vhf_problem,
        hid_total,hid_started,hid_problem,hid_count,(unsigned)enum_result,
        (int)service(L"AppleSpi3Diag"),(int)service(L"vhf"),
        (int)service(L"mshidkmdf"),(int)service(L"kbdhid"),
        (int)service(L"Wdf01000"),(int)service(L"AppleNvmeSart3"));
    save();
}
static LRESULT CALLBACK proc(HWND h,UINT m,WPARAM w,LPARAM l) {
    if(m==WM_TIMER){refresh();InvalidateRect(h,0,TRUE);return 0;}
    if(m==WM_PAINT){PAINTSTRUCT p;HDC dc=BeginPaint(h,&p);RECT r;GetClientRect(h,&r);r.left+=18;r.top+=14;SelectObject(dc,font);SetBkMode(dc,TRANSPARENT);DrawTextW(dc,text,-1,&r,DT_LEFT|DT_NOPREFIX);EndPaint(h,&p);return 0;}
    if(m==WM_DESTROY){PostQuitMessage(0);return 0;}
    return DefWindowProcW(h,m,w,l);
}
void mainCRTStartup(void) {
    WNDCLASSW c={0};HINSTANCE inst=GetModuleHandleW(0);c.lpfnWndProc=proc;c.hInstance=inst;c.lpszClassName=L"AuroraInputStatus";c.hbrBackground=(HBRUSH)(COLOR_WINDOW+1);c.hCursor=LoadCursorW(0,IDC_ARROW);
    if(!RegisterClassW(&c))ExitProcess(2);
    font=CreateFontW(26,0,0,0,FW_NORMAL,FALSE,FALSE,FALSE,DEFAULT_CHARSET,0,0,0,FIXED_PITCH,L"Consolas");
    int screen=GetSystemMetrics(SM_CXSCREEN),width=screen*2/3-40;if(width>1000)width=1000;if(width<500)width=500;
    HWND h=CreateWindowExW(WS_EX_TOPMOST,c.lpszClassName,L"Aurora input status v20",WS_OVERLAPPEDWINDOW,screen-width-20,20,width,650,0,0,inst,0);
    if(!h)ExitProcess(3);refresh();ShowWindow(h,SW_SHOW);UpdateWindow(h);SetTimer(h,1,5000,0);
    MSG m;while(GetMessageW(&m,0,0,0)>0){TranslateMessage(&m);DispatchMessageW(&m);}ExitProcess(0);
}
