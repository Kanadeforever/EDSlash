#include "../TestAssert.h"
#include "../../src/Modules/Controller/EnemyOutline.c"
#include <stdio.h>
#include <stdlib.h>

static unsigned checks;
#define CHECK(x) TEST_CHECK(checks,x,fprintf(stderr,"描边回放失败：%d行\n",__LINE__);exit(1);)

/* 用内存画布复现DirectDraw的锁定接口。原绘制仍由测试体单独写入，
 * 让测试能够区分身体、其它效果和前景物件三个不同的绘制阶段。 */
static IDirectDrawSurface surface;
static IDirectDrawSurfaceVtbl vtable;
static BYTE wrapper[0x31];
static unsigned char pixels[6][28];
static DWORD bits, red_mask, green_mask, blue_mask;
static bool locked_canvas;
static bool same_canvas=true;

static HRESULT WINAPI lock_fixture(IDirectDrawSurface *self,RECT *rect,DDSURFACEDESC *desc,DWORD flags,HANDLE event)
{
    CHECK(self==&surface && !rect && flags==DDLOCK_WAIT && !event && !locked_canvas);
    locked_canvas=true;
    desc->dwWidth=6;
    desc->dwHeight=6;
    desc->lPitch=sizeof pixels[0];
    desc->lpSurface=pixels;
    desc->ddpfPixelFormat.dwFlags=DDPF_RGB;
    desc->ddpfPixelFormat.dwRGBBitCount=bits;
    desc->ddpfPixelFormat.dwRBitMask=red_mask;
    desc->ddpfPixelFormat.dwGBitMask=green_mask;
    desc->ddpfPixelFormat.dwBBitMask=blue_mask;
    return S_OK;
}

static HRESULT WINAPI unlock_fixture(IDirectDrawSurface *self,void *data)
{
    CHECK(self==&surface && data==pixels && locked_canvas);
    locked_canvas=false;
    return S_OK;
}

static void pixel_set(unsigned x,unsigned y,uint32_t value)
{ memcpy(pixels[y]+x*(bits/8),&value,bits/8); }

static uint32_t pixel_get(unsigned x,unsigned y)
{
    uint32_t value=0;
    memcpy(&value,pixels[y]+x*(bits/8),bits/8);
    return value;
}

static void render(bool target_locked)
{
    memset(pixels,0,sizeof pixels);
    capture.rect=(RECT){-1,-1,5,5};
    CHECK(sample(wrapper,BEFORE_BODY,false));
    uint32_t body=red_mask|green_mask;
    for (unsigned y=1;y<=3;++y) for (unsigned x=1;x<=3;++x) pixel_set(x,y,body);
    CHECK(sample(wrapper,AFTER_BODY,false));
    /* 角色绘制后的效果画在右上边缘。在前景覆盖之前已被采样，应保留原色。 */
    pixel_set(3,1,blue_mask);
    CHECK(sample(wrapper,BEFORE_TERRAIN,false));
    for (unsigned y=0;y<=3;++y) for (unsigned x=0;x<=2;++x) pixel_set(x,y,0);
    CHECK(sample(wrapper,AFTER_TERRAIN,target_locked));
    uint32_t ink=(red_mask>>1 & red_mask);
    if (!target_locked) ink|=(green_mask>>1 & green_mask)|(blue_mask>>1 & blue_mask);
    CHECK(pixel_get(1,1)==ink && pixel_get(2,3)==ink);
    CHECK(pixel_get(2,2)==0 && pixel_get(0,1)==0 && pixel_get(3,1)==blue_mask);
    CHECK(pixel_get(3,2)==body && !locked_canvas);
    /* 下一次没有任何前景像素发生变化，白线与红线均不应出现。 */
    CHECK(sample(wrapper,BEFORE_TERRAIN,false));
    CHECK(sample(wrapper,AFTER_TERRAIN,!target_locked));
    CHECK(pixel_get(1,1)==ink);
}

int main(void)
{
    surface.lpVtbl=&vtable;
    vtable.Lock=lock_fixture;
    vtable.Unlock=unlock_fixture;
    IDirectDrawSurface *ptr=&surface;
    memcpy(wrapper+0x2D,&ptr,sizeof ptr);
    bits=16;red_mask=0xF800;green_mask=0x07E0;blue_mask=0x1F;
    render(false);
    render(true);
    red_mask=0x7C00;green_mask=0x03E0;
    render(false);
    bits=24;red_mask=0xFF0000;green_mask=0xFF00;blue_mask=0xFF;
    render(true);
    bits=32;
    render(false);
    same_canvas=false;
    CHECK(!sample(wrapper,BEFORE_BODY,false));
    return 0;
}

/* 链接生产绘制文件所需的游戏接口。像素回放不安装机器码补丁。 */
const Profile *g_profile;
void *ReadPtr(const void *p,unsigned off)
{
    void *value=NULL;
    if (p==wrapper && off==0x2D && same_canvas) memcpy(&value,wrapper+off,sizeof value);
    return value;
}
bool Memory_Readable(const void *p,size_t n) {return false;}
bool Memory_Patch(void *p,const void *data,size_t n) {return false;}
void *Game_Player(void) {return NULL;}
bool Game_Enemy(void *role,void *candidate) {return false;}
bool Target_IsDisplayedLock(void *role) {return false;}
int RuntimeConfig_GetInt(ConfigId id) {return 0;}
int X86Detour_Install(X86Detour *d,unsigned long target,unsigned long replacement,unsigned long overwrite) {return 0;}
int X86Detour_Remove(X86Detour *d) {return 1;}
