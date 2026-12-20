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

static void render(unsigned ink,uint32_t packed_ink)
{
    memset(pixels,0,sizeof pixels);
    capture.rect=(RECT){-1,-1,5,5};
    CHECK(sample(wrapper,BEFORE_BODY,0));
    uint32_t body=red_mask|green_mask;
    for (unsigned y=1;y<=3;++y) for (unsigned x=1;x<=3;++x) pixel_set(x,y,body);
    CHECK(sample(wrapper,AFTER_BODY,0));
    /* 角色绘制后的效果画在右上边缘。在前景覆盖之前已被采样，应保留原色。 */
    pixel_set(3,1,blue_mask);
    CHECK(sample(wrapper,BEFORE_TERRAIN,0));
    for (unsigned y=0;y<=3;++y) for (unsigned x=0;x<=2;++x) pixel_set(x,y,0);
    CHECK(sample(wrapper,AFTER_TERRAIN,ink));
    CHECK(pixel_get(1,1)==0 && pixel_get(2,3)==0);
    /* 模拟后续物件和战斗特效盖住同一区域。场景收尾才画线，线下仍保留原特效。 */
    pixel_set(1,1,blue_mask);
    pixel_set(2,2,blue_mask);
    finish_outline(wrapper);
    CHECK(pixel_get(1,1)==packed_ink && pixel_get(2,3)==packed_ink);
    CHECK(pixel_get(2,2)==blue_mask && pixel_get(0,1)==0 && pixel_get(3,1)==blue_mask);
    CHECK(pixel_get(3,2)==body && !locked_canvas);
    /* 下一次没有前景覆盖变化，也不会补画已经消费的旧帧描边。 */
    pixel_set(1,1,0);
    CHECK(sample(wrapper,BEFORE_TERRAIN,0));
    CHECK(sample(wrapper,AFTER_TERRAIN,ink));
    finish_outline(wrapper);
    CHECK(pixel_get(1,1)==0 && pending_count==0);
}

int main(void)
{
    surface.lpVtbl=&vtable;
    vtable.Lock=lock_fixture;
    vtable.Unlock=unlock_fixture;
    IDirectDrawSurface *ptr=&surface;
    memcpy(wrapper+0x2D,&ptr,sizeof ptr);
    bits=16;red_mask=0xF800;green_mask=0x07E0;blue_mask=0x1F;
    render(ENEMY_INK,0xFF51);
    render(HIT_INK,0xFA49);
    render(PLAYER_INK,0x8EDF);
    red_mask=0x7C00;green_mask=0x03E0;
    render(ENEMY_INK,0x7FB1);
    bits=24;red_mask=0xFF0000;green_mask=0xFF00;blue_mask=0xFF;
    render(HIT_INK,0xFF4848);
    bits=32;
    render(PLAYER_INK,0x8DDAFF);
    same_canvas=false;
    CHECK(!sample(wrapper,BEFORE_BODY,0));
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
bool Guard_RecentlyHit(void *player,void *enemy) {return false;}
int RuntimeConfig_GetInt(ConfigId id) {return 0;}
int X86Detour_Install(X86Detour *d,unsigned long target,unsigned long replacement,unsigned long overwrite) {return 0;}
int X86Detour_Remove(X86Detour *d) {return 1;}
