/* SPDX-License-Identifier: MPL-2.0 */
/* modem-check: read-only look at modems and COM ports, writes modem-check.txt next to itself 
 * Build: i686-w64-mingw32-gcc -O2 -mcrtdll=msvcrt-os -D_WIN32_WINNT=0x0501 -static -o modem-check.exe modem-check.c -lsetupapi -lcfgmgr32 */
#include <winsock2.h>
#include <windows.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
static FILE *F;
static void say(const char *f, ...){ va_list a; va_start(a,f); vprintf(f,a); va_end(a); va_start(a,f); vfprintf(F,f,a); va_end(a); fflush(F); }
static void val(HKEY k,const char*n){ char b[256]; DWORD t=0,l=sizeof b-1; if(!RegQueryValueExA(k,n,NULL,&t,(BYTE*)b,&l)&&t==REG_SZ){ b[l<255?l:255]=0; say("      %s = %s\n",n,b);} }
static void devices(void){
  HDEVINFO s=SetupDiGetClassDevsA(NULL,NULL,NULL,DIGCF_ALLCLASSES|DIGCF_PRESENT); SP_DEVINFO_DATA d; DWORD i;
  if(s==INVALID_HANDLE_VALUE){ say("device list failed: %lu\n",GetLastError()); return; }
  for(i=0;;i++){ char hw[1024]="",cl[64]="",nm[256]="",en[64]="",drv[256]=""; ULONG st=0,pr=0; HKEY k;
    memset(&d,0,sizeof d); d.cbSize=sizeof d; if(!SetupDiEnumDeviceInfo(s,i,&d)) break;
    SetupDiGetDeviceRegistryPropertyA(s,&d,SPDRP_HARDWAREID,NULL,(BYTE*)hw,sizeof hw-2,NULL);
    SetupDiGetDeviceRegistryPropertyA(s,&d,SPDRP_CLASS,NULL,(BYTE*)cl,sizeof cl-1,NULL);
    if(_stricmp(cl,"Ports")&&_stricmp(cl,"Modem")&&!strstr(hw,"05AC")&&!strstr(hw,"05ac")) continue;
    if(!SetupDiGetDeviceRegistryPropertyA(s,&d,SPDRP_FRIENDLYNAME,NULL,(BYTE*)nm,sizeof nm-1,NULL))
      SetupDiGetDeviceRegistryPropertyA(s,&d,SPDRP_DEVICEDESC,NULL,(BYTE*)nm,sizeof nm-1,NULL);
    SetupDiGetDeviceRegistryPropertyA(s,&d,SPDRP_ENUMERATOR_NAME,NULL,(BYTE*)en,sizeof en-1,NULL);
    SetupDiGetDeviceRegistryPropertyA(s,&d,SPDRP_DRIVER,NULL,(BYTE*)drv,sizeof drv-1,NULL);
    CM_Get_DevNode_Status(&st,&pr,d.DevInst,0);
    say("  [%s] %s\n      id %s  bus %s  status %08lX problem %lu  driver %s\n",cl,nm,hw,en,st,pr,drv[0]?drv:"none");
    if((k=SetupDiOpenDevRegKey(s,&d,DICS_FLAG_GLOBAL,0,DIREG_DEV,KEY_READ))!=INVALID_HANDLE_VALUE){ val(k,"PortName"); RegCloseKey(k);}
    if((k=SetupDiOpenDevRegKey(s,&d,DICS_FLAG_GLOBAL,0,DIREG_DRV,KEY_READ))!=INVALID_HANDLE_VALUE){ val(k,"AttachedTo"); val(k,"DriverVersion"); RegCloseKey(k);}
  }
  SetupDiDestroyDeviceInfoList(s);
}
static void trial(const char *com,int way){
  static const char *const W[]={"like DreamDial","port left as it is","115200, hardware flow","like DreamDial, 2 s pause first"};
  char p[32],hex[200]="",txt[80]=""; HANDLE h; DCB b; COMMTIMEOUTS t; OVERLAPPED o; DWORD n=0,st=0,er=0; COMSTAT cs; int c; DWORD end; size_t got=0;
  sprintf(p,"\\\\.\\%s",com); h=CreateFileA(p,GENERIC_READ|GENERIC_WRITE,0,NULL,OPEN_EXISTING,FILE_FLAG_OVERLAPPED,NULL);
  if(h==INVALID_HANDLE_VALUE){ say("    %s: open failed, error %lu\n",W[way],GetLastError()); return; }
  say("    %s:",W[way]);
  if(way!=1){ if(!SetupComm(h,4096,4096)) say(" SetupComm=%lu",GetLastError()); }
  memset(&b,0,sizeof b); b.DCBlength=sizeof b; if(!GetCommState(h,&b)){ say(" GetCommState=%lu, skipped\n",GetLastError()); CloseHandle(h); return; }
  say(" was %lu/%d fl%d%d",b.BaudRate,b.ByteSize,(int)b.fOutxCtsFlow,(int)b.fOutxDsrFlow);
  if(way!=1){ b.BaudRate=way==2?115200:57600; b.fBinary=1; b.fParity=0; b.ByteSize=8; b.Parity=0; b.StopBits=0; b.fOutxCtsFlow=way==2; b.fOutxDsrFlow=0; b.fDsrSensitivity=0; b.fOutX=b.fInX=b.fNull=b.fErrorChar=b.fAbortOnError=0; b.fDtrControl=1; b.fRtsControl=way==2?2:1;
    if(!SetCommState(h,&b)) say(" SetCommState=%lu",GetLastError()); }
  memset(&t,0,sizeof t); t.ReadIntervalTimeout=MAXDWORD; if(!SetCommTimeouts(h,&t)) say(" SetCommTimeouts=%lu",GetLastError());
  if(way!=1) PurgeComm(h,15);
  EscapeCommFunction(h,SETDTR); EscapeCommFunction(h,SETRTS);
  if(way==3) Sleep(2000);
  memset(&o,0,sizeof o); o.hEvent=CreateEventA(NULL,TRUE,FALSE,NULL);
  for(c=0;c<2;c++){
    ResetEvent(o.hEvent); n=0;
    if(!WriteFile(h,"AT\r",3,&n,&o)){ er=GetLastError(); if(er!=ERROR_IO_PENDING){ say(" write=%lu",er); break; }
      if(WaitForSingleObject(o.hEvent,1500)!=WAIT_OBJECT_0){ say(" write stuck"); CancelIo(h); }
      GetOverlappedResult(h,&o,&n,TRUE); }
    say(" sent %lu",n); end=GetTickCount()+1500;
    while((long)(end-GetTickCount())>0&&!strstr(txt,"OK")){ BYTE r[64]; DWORD i; memset(&cs,0,sizeof cs);
      if(!ClearCommError(h,&er,&cs)){ say(" ClearCommError=%lu",GetLastError()); break; }
      ResetEvent(o.hEvent); n=0;   /* read even if the queue says 0: some drivers don't count */
      if(!ReadFile(h,r,32,&n,&o)){ if(GetLastError()!=ERROR_IO_PENDING){ say(" read=%lu",GetLastError()); break; }
        if(WaitForSingleObject(o.hEvent,200)!=WAIT_OBJECT_0) CancelIo(h);
        GetOverlappedResult(h,&o,&n,TRUE); }
      if(n) say(" [queue said %lu, read %lu]",cs.cbInQue,n);
      for(i=0;i<n&&got<60;i++){ sprintf(hex+strlen(hex),"%02X ",r[i]); txt[got++]=r[i]>=32&&r[i]<127?(char)r[i]:'.'; txt[got]=0; }
      Sleep(10); }
    if(strstr(txt,"OK")) break;
  }
  GetCommModemStatus(h,&st);
  say(" lines%s%s%s%s answer \"%s\" (%s)\n",st&MS_CTS_ON?" CTS":"",st&MS_DSR_ON?" DSR":"",st&MS_RLSD_ON?" CD":"",st?"":" none",txt,hex);
  CloseHandle(o.hEvent); CloseHandle(h); Sleep(500);
}
int main(void){ char me[MAX_PATH],*q; static char dev[65536]; OSVERSIONINFOA v; SYSTEMTIME t; int i;
  GetModuleFileNameA(NULL,me,sizeof me-20); q=strrchr(me,'\\'); strcpy(q?q+1:me,"modem-check.txt");
  if(!(F=fopen(me,"w"))){ F=fopen("nul","w"); printf("(can't write %s, please copy the text below)\n",me); }
  GetLocalTime(&t); v.dwOSVersionInfoSize=sizeof v; GetVersionExA(&v);
  say("modem-check %02d:%02d:%02d Windows %lu.%lu\nClose DreamDial first. This takes under a minute.\n\nDevices:\n",t.wHour,t.wMinute,t.wSecond,v.dwMajorVersion,v.dwMinorVersion);
  devices(); say("\nPorts:\n");
  for(i=1;i<=64;i++){ char c[8]; int w; sprintf(c,"COM%d",i); if(!QueryDosDeviceA(c,dev,sizeof dev)) continue;
    say("  %s -> %s\n",c,dev); for(w=0;w<4;w++) trial(c,w); }
  say("\nDone.\n"); fclose(F); printf("\nSaved in %s\nPress Enter to close.",me); getchar(); return 0; }
