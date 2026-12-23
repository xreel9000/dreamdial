/* SPDX-License-Identifier: MPL-2.0 */
/* apple-voice: turns voice mode of Apple's modem driver (Motorola SM56 USB) on or off.
 * One value, VoiceProfile, in the modem's own class key; bit 0 = voice (class 8) allowed. 
 * Build: i686-w64-mingw32-gcc -O2 -mcrtdll=msvcrt-os -D_WIN32_WINNT=0x0501 -static -o apple-voice.exe apple-voice.c */
#include <windows.h>
#include <stdio.h>
#include <string.h>
static const char CLS[]="SYSTEM\\CurrentControlSet\\Control\\Class\\{4D36E96D-E325-11CE-BFC1-08002BE10318}";
int main(void){ HKEY c,k; DWORD i,found=0; char sub[64],path[256],id[256],name[256],ans[8]; LONG e;
  if((e=RegOpenKeyExA(HKEY_LOCAL_MACHINE,CLS,0,KEY_READ,&c))){ printf("Can't read the modem list (error %ld).\n",e); goto end; }
  for(i=0;;i++){ DWORD l=sizeof sub,t; BYTE v[4]={0}; int on;
    if(RegEnumKeyExA(c,i,sub,&l,NULL,NULL,NULL,NULL)) break;
    snprintf(path,sizeof path,"%s\\%s",CLS,sub);
    if(RegOpenKeyExA(HKEY_LOCAL_MACHINE,path,0,KEY_READ,&k)) continue;
    l=sizeof id-1; memset(id,0,sizeof id); if(RegQueryValueExA(k,"MatchingDeviceId",NULL,&t,(BYTE*)id,&l)||t!=REG_SZ) id[0]=0;
    l=sizeof name-1; memset(name,0,sizeof name); if(RegQueryValueExA(k,"FriendlyName",NULL,&t,(BYTE*)name,&l)||t!=REG_SZ) strcpy(name,"Apple USB Modem");
    l=sizeof v; if(RegQueryValueExA(k,"VoiceProfile",NULL,&t,v,&l)) v[0]=0;
    RegCloseKey(k); _strlwr(id);
    if(!strstr(id,"vid_05ac&pid_1401")) continue;
    found++; on=v[0]&1;
    printf("%s\nVoice mode is %s. Turn it %s? (y/n) ",name,on?"ON":"OFF",on?"off":"on"); fflush(stdout);
    if(!fgets(ans,sizeof ans,stdin)||(ans[0]!='y'&&ans[0]!='Y')){ printf("Nothing changed.\n"); continue; }
    if((e=RegOpenKeyExA(HKEY_LOCAL_MACHINE,path,0,KEY_SET_VALUE,&k))){ printf("Not allowed (error %ld): use an administrator account.\n",e); continue; }
    if(on) e=RegDeleteValueA(k,"VoiceProfile"); else { BYTE w[4]={1,0,0,0}; e=RegSetValueExA(k,"VoiceProfile",0,REG_BINARY,w,4); }
    RegCloseKey(k);
    if(e) printf("Failed (error %ld).\n",e); else printf("Done. Now unplug the modem, wait 5 seconds and plug it into the same USB port.\n");
  }
  RegCloseKey(c);
  if(!found) printf("The Apple modem's driver isn't installed on this PC.\n");
end: printf("\nPress Enter to close."); getchar(); return 0; }
