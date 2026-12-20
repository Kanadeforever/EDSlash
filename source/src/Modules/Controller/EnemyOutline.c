#include "Plugin.h"
#include "EnemyOutline.h"
#include "Guard.h"
#include "../../Runtime/X86Detour.h"
#include <ddraw.h>
#include <limits.h>
#include <string.h>

/* 原画布尺寸取自DirectDraw。每个敌人只存自己的裁剪区域，超出缓存时跳过该敌人。 */
enum { MAX_PIXELS = 512 * 512, MAX_OUTLINE_PIXELS = 65536 };
typedef struct { int x,y,width,height; } DrawRect;
typedef void (__fastcall *SceneDraw)(void *,void *);
typedef int (__fastcall *RoleDraw)(void *,void *,void *);
typedef int (__fastcall *TerrainDraw)(void *,void *,void *,const DrawRect *,int);
typedef int (__fastcall *ScaledDraw)(void *,void *,void *,const int *,uintptr_t,int,int);
typedef int (__fastcall *BodyDaoJian)(void *,void *,void *,int,int,int,const DrawRect *);
typedef int (__cdecl *BodyWaiZhuan)(void *,void *,int,int,const DrawRect *);

/* 两作的Steam和非Steam基线分别共用这些CALL。按原CALL目标校验后才会安装。 */
typedef struct {
    uintptr_t role,body,body_call[2],scaled,scaled_call[2],terrain,terrain_call;
    uintptr_t scene,scene_call;
} OutlineProfile;
static const OutlineProfile dao = {0x41F500,0x4E75F0,{0x41F839,0x41F8A0},
    0x41EBB0,{0x41F811,0x41F87E},0x431290,0x420498,0x407220,0x4048E7};
static const OutlineProfile wai = {0x427B70,0x4EE030,{0x427E8E,0x427EDE},
    0x4271E0,{0x427E6C,0},0x43A930,0x428A7D,0x40E280,0x40B8A7};
static const OutlineProfile *profile;
static X86Detour role_entry;
static struct {
    uintptr_t site;
    BYTE original[5],installed[5];
} calls[6];
static unsigned call_count;
static bool ready;
static struct {
    void *role,*canvas;
    RECT rect;
    unsigned bytes;
    uint32_t rgb;
    bool has_body,has_terrain;
} capture;
static uint32_t prior[MAX_PIXELS];
static BYTE body_mask[MAX_PIXELS];
/* 只记录本次场景绘制产生的轮廓坐标，避免轮廓被后画物件盖掉，
 * 也避免已画轮廓混入后续角色的原始像素比较。 */
static void *frame_canvas;
static struct { LONG x,y; unsigned ink; } pending[MAX_OUTLINE_PIXELS];
static unsigned pending_count;

/* 显存可由窗口包装器提供，按每帧实际像素格式处理常见的16、24和32位RGB。
 * 只在采样或帧末着色期间持有锁，原绘制进行时已交还画布。 */
typedef struct {
    IDirectDrawSurface *surface;
    DDSURFACEDESC desc;
    unsigned bytes;
} Canvas;

static bool lock_canvas(Canvas *canvas,void *wrapper)
{
    canvas->surface=ReadPtr(wrapper,0x2D);
    if (!canvas->surface) return false;
    memset(&canvas->desc,0,sizeof canvas->desc);
    canvas->desc.dwSize=sizeof canvas->desc;
    return SUCCEEDED(canvas->surface->lpVtbl->Lock(canvas->surface,NULL,&canvas->desc,DDLOCK_WAIT,NULL));
}

static bool clip_rect(Canvas *canvas,RECT *rect)
{
    const DDPIXELFORMAT *pf=&canvas->desc.ddpfPixelFormat;
    unsigned bits=pf->dwRGBBitCount;
    bool supported=bits==16 ? ((pf->dwRBitMask==0xF800 && pf->dwGBitMask==0x07E0) ||
        (pf->dwRBitMask==0x7C00 && pf->dwGBitMask==0x03E0)) && pf->dwBBitMask==0x1F :
        (bits==24 || bits==32) && pf->dwRBitMask==0xFF0000 &&
        pf->dwGBitMask==0x00FF00 && pf->dwBBitMask==0x0000FF;
    if (!(pf->dwFlags&DDPF_RGB) || !supported || !canvas->desc.lpSurface ||
        canvas->desc.lPitch<=0 || canvas->desc.dwWidth>INT_MAX || canvas->desc.dwHeight>INT_MAX) return false;
    canvas->bytes=bits/8;
    if ((unsigned)canvas->desc.lPitch/canvas->bytes<canvas->desc.dwWidth) return false;
    if (rect->left<0) rect->left=0;
    if (rect->top<0) rect->top=0;
    if (rect->right>(LONG)canvas->desc.dwWidth) rect->right=(LONG)canvas->desc.dwWidth;
    if (rect->bottom>(LONG)canvas->desc.dwHeight) rect->bottom=(LONG)canvas->desc.dwHeight;
    return rect->right>rect->left && rect->bottom>rect->top;
}

/* 颜色以RGB表示；写入前按画布的通道位数取整，保留高位等非RGB数据。 */
enum { ENEMY_INK=0xFFEB88, HIT_INK=0xFF4848, PLAYER_INK=0x8DDAFF };
static uint32_t canvas_ink(unsigned ink,uint32_t green,unsigned bytes)
{
    if (bytes!=2) return ink;
    if (green==0x07E0) return ((ink>>8)&0xF800)|((ink>>5)&0x07E0)|((ink>>3)&0x1F);
    return ((ink>>9)&0x7C00)|((ink>>6)&0x03E0)|((ink>>3)&0x1F);
}

enum { BEFORE_BODY, AFTER_BODY, BEFORE_TERRAIN, AFTER_TERRAIN };
static bool sample(void *wrapper, int stage,unsigned ink)
{
    Canvas canvas;
    if (!lock_canvas(&canvas,wrapper)) return false;
    RECT rect=capture.rect;
    bool valid=clip_rect(&canvas,&rect);
    unsigned width=valid ? rect.right-rect.left : 0;
    unsigned height=valid ? rect.bottom-rect.top : 0;
    const DDPIXELFORMAT *pf=&canvas.desc.ddpfPixelFormat;
    uint32_t red=pf->dwRBitMask,green=pf->dwGBitMask,blue=pf->dwBBitMask;
    uint32_t rgb=red|green|blue;
    valid=valid && width<=MAX_PIXELS/height;
    if (stage==BEFORE_BODY && valid) {
        capture.rect=rect;
        capture.bytes=canvas.bytes;
        capture.rgb=rgb;
    } else {
        valid=valid && EqualRect(&rect,&capture.rect) && canvas.bytes==capture.bytes && rgb==capture.rgb;
    }
    if (valid) {
        BYTE *row=(BYTE *)canvas.desc.lpSurface+(size_t)rect.top*canvas.desc.lPitch+
            (size_t)rect.left*canvas.bytes;
        for (unsigned y=0;y<height;++y,row+=canvas.desc.lPitch) {
            BYTE *p=row;
            for (unsigned x=0;x<width;++x,p+=canvas.bytes) {
                unsigned i=y*width+x;
                uint32_t pixel=0;
                memcpy(&pixel,p,canvas.bytes);
                if (stage==AFTER_BODY) body_mask[i]=((pixel^prior[i])&rgb)!=0;
                else if (stage!=AFTER_TERRAIN) prior[i]=pixel;
                else if (body_mask[i] && ((pixel^prior[i])&rgb) &&
                    ((x && !body_mask[i-1]) || (x+1<width && !body_mask[i+1]) ||
                     (y && !body_mask[i-width]) || (y+1<height && !body_mask[i+width]))) {
                    /* 保存确实被前景覆盖的边缘像素。场景画完后再按这一像素着色。 */
                    if (pending_count<MAX_OUTLINE_PIXELS) {
                        pending[pending_count].x=rect.left+(LONG)x;
                        pending[pending_count].y=rect.top+(LONG)y;
                        pending[pending_count++].ink=ink;
                    }
                }
            }
        }
    }
    canvas.surface->lpVtbl->Unlock(canvas.surface,canvas.desc.lpSurface);
    return valid;
}

static void finish_outline(void *wrapper)
{
    /* 帧末只锁一次表面。即使表面丢失或换了尺寸，旧轮廓也不会留到下一帧。 */
    unsigned count=pending_count;
    pending_count=0;
    Canvas canvas;
    if (!count || !lock_canvas(&canvas,wrapper)) return;
    RECT surface={0,0,LONG_MAX,LONG_MAX};
    if (clip_rect(&canvas,&surface)) {
        const DDPIXELFORMAT *pf=&canvas.desc.ddpfPixelFormat;
        uint32_t rgb=pf->dwRBitMask|pf->dwGBitMask|pf->dwBBitMask;
        for (unsigned i=0;i<count;++i) {
            LONG x=pending[i].x,y=pending[i].y;
            if (x>=surface.right || y>=surface.bottom) continue;
            BYTE *p=(BYTE *)canvas.desc.lpSurface+(size_t)y*canvas.desc.lPitch+(size_t)x*canvas.bytes;
            uint32_t pixel=0;
            memcpy(&pixel,p,canvas.bytes);
            pixel=(pixel&~rgb)|canvas_ink(pending[i].ink,pf->dwGBitMask,canvas.bytes);
            memcpy(p,&pixel,canvas.bytes);
        }
    }
    canvas.surface->lpVtbl->Unlock(canvas.surface,canvas.desc.lpSurface);
}

static void __fastcall scene_draw(void *self,void *unused)
{
    SceneDraw original=(SceneDraw)profile->scene;
    if (!ready || frame_canvas || !RuntimeConfig_GetInt(CONFIG_ENEMY_OUTLINE)) {
        original(self,NULL);
        return;
    }
    /* 原场景调用优先使用 +0x24C 的画布，缺失时用首字段。原函数返回时
     * 场景及战斗特效均已完成，后续的画面缩放和 HUD 仍沿原版时序。 */
    frame_canvas=ReadPtr(self,0x24C);
    if (!frame_canvas) frame_canvas=ReadPtr(self,0);
    pending_count=0;
    original(self,NULL);
    finish_outline(frame_canvas);
    frame_canvas=NULL;
}

static bool before_body(void *canvas,const DrawRect *clip)
{
    DrawRect bounds;
    if (canvas!=capture.canvas || !capture.role || capture.has_body) return false;
    /* +0x34就是原前景回画采用的画布坐标。多取一圈像素判断轮廓邻接。 */
    memcpy(&bounds,(const BYTE *)capture.role+0x34,sizeof bounds);
    if (bounds.width<=0 || bounds.height<=0 || bounds.width>4096 || bounds.height>4096 ||
        bounds.x < -32768 || bounds.y < -32768 || bounds.x>32768 || bounds.y>32768) return false;
    capture.rect=(RECT){bounds.x-1,bounds.y-1,bounds.x+bounds.width+1,bounds.y+bounds.height+1};
    if (clip && clip->width>0 && clip->height>0) {
        if (capture.rect.left<clip->x) capture.rect.left=clip->x;
        if (capture.rect.top<clip->y) capture.rect.top=clip->y;
        if (capture.rect.right>clip->x+clip->width) capture.rect.right=clip->x+clip->width;
        if (capture.rect.bottom>clip->y+clip->height) capture.rect.bottom=clip->y+clip->height;
    }
    return sample(canvas,BEFORE_BODY,0);
}

static int __fastcall body_dao(void *animation,void *unused,void *canvas,int x,int y,int shade,const DrawRect *clip)
{
    bool sampled=before_body(canvas,clip);
    int result=((BodyDaoJian)profile->body)(animation,NULL,canvas,x,y,shade,clip);
    if (sampled) capture.has_body=sample(canvas,AFTER_BODY,0);
    return result;
}

static int __cdecl body_wai(void *animation,void *canvas,int x,int y,const DrawRect *clip)
{
    bool sampled=before_body(canvas,clip);
    int result=((BodyWaiZhuan)profile->body)(animation,canvas,x,y,clip);
    if (sampled) capture.has_body=sample(canvas,AFTER_BODY,0);
    return result;
}

/* 角色缩放体仍使用原程序的拉伸和透明键处理，并从实际输出取得轮廓。 */
static int __fastcall scaled_body(void *role,void *unused,void *canvas,const int *position,
                                 uintptr_t source,int style,int shade)
{
    bool sampled=before_body(canvas,NULL);
    int result=((ScaledDraw)profile->scaled)(role,NULL,canvas,position,source,style,shade);
    if (sampled) capture.has_body=sample(canvas,AFTER_BODY,0);
    return result;
}

static int __fastcall terrain_draw(void *object,void *unused,void *canvas,const DrawRect *rect,int style)
{
    /* 原版只在深度和投影范围相交时回画前景物件。取第一个物件绘制之前的像素，
     * 避免把角色阴影、锁定圈和附加特效误算成前景遮挡。 */
    if (capture.has_body && canvas==capture.canvas && !capture.has_terrain) {
        capture.has_terrain=sample(canvas,BEFORE_TERRAIN,0);
        if (!capture.has_terrain) capture.has_body=false;
    }
    return ((TerrainDraw)profile->terrain)(object,NULL,canvas,rect,style);
}

static int __fastcall role_draw(void *role,void *unused,void *canvas)
{
    RoleDraw original=(RoleDraw)role_entry.gateway;
    if (!frame_canvas || canvas!=frame_canvas || capture.role)
        return original(role,NULL,canvas);
    void *player=Game_Player();
    if (!player || (player!=role && !Game_Enemy(player,role))) return original(role,NULL,canvas);
    capture.role=role;
    capture.canvas=canvas;
    int result=original(role,NULL,canvas);
    if (capture.has_terrain) {
        unsigned ink=player==role ? PLAYER_INK : Guard_RecentlyHit(player,role) ? HIT_INK : ENEMY_INK;
        sample(canvas,AFTER_TERRAIN,ink);
    }
    memset(&capture,0,sizeof capture);
    return result;
}

/* 先确认该点仍是原CALL，卸载也只替换本模块自己写入的完整五字节。 */
static bool hook_call(uintptr_t site,uintptr_t original,uintptr_t replacement)
{
    BYTE expected[5]={0xE8},installed[5]={0xE8};
    uint32_t displacement=(uint32_t)(original-site-5);
    memcpy(expected+1,&displacement,4);
    displacement=(uint32_t)(replacement-site-5);
    memcpy(installed+1,&displacement,4);
    if (!Memory_Readable((void *)site,5) || memcmp((void *)site,expected,5) ||
        !Memory_Patch((void *)site,installed,5)) return false;
    calls[call_count].site=site;
    memcpy(calls[call_count].original,expected,5);
    memcpy(calls[call_count++].installed,installed,5);
    return true;
}

void EnemyOutline_Shutdown(void)
{
    ready=false;
    pending_count=0;
    frame_canvas=NULL;
    while (call_count) {
        --call_count;
        void *site=(void *)calls[call_count].site;
        if (Memory_Readable(site,5) && !memcmp(site,calls[call_count].installed,5))
            Memory_Patch(site,calls[call_count].original,5);
    }
    X86Detour_Remove(&role_entry);
}

bool EnemyOutline_Initialize(void)
{
    bool expansion=g_profile->game_id==GAME_ID_WAIZHUAN;
    profile=expansion ? &wai : &dao;
    uintptr_t body=expansion ? (uintptr_t)body_wai : (uintptr_t)body_dao;
    uintptr_t scaled=(uintptr_t)scaled_body;
    if (X86Detour_Install(&role_entry,(unsigned long)profile->role,(unsigned long)role_draw,6) &&
        hook_call(profile->body_call[0],profile->body,body) &&
        hook_call(profile->body_call[1],profile->body,body) &&
        hook_call(profile->scaled_call[0],profile->scaled,scaled) &&
        (!profile->scaled_call[1] || hook_call(profile->scaled_call[1],profile->scaled,scaled)) &&
        hook_call(profile->terrain_call,profile->terrain,(uintptr_t)terrain_draw) &&
        hook_call(profile->scene_call,profile->scene,(uintptr_t)scene_draw)) {
        ready=true;
        return true;
    }
    EnemyOutline_Shutdown();
    return false;
}
