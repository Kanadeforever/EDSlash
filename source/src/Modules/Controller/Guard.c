#include "ControllerText.h"
#include "Guard.h"
#include "../../Runtime/Perf.h"
#include "Combat.h"
#include "Target.h"
#include <math.h>
#include <string.h>

typedef void (__fastcall *Adjust)(void *, void *,float);
typedef int (__fastcall *RoleAction)(void *, void *,int,int,int,int,int,int);
static bool installed,dodge_latched,dodge_request;
static bool charge_guard_on_hit=true;
static bool free_run=true;
static int guard_hit_cost=-1,attack_hit_recovery=-1;
static void *dodge_actor;
static unsigned dodge_retries;
/* 这些标量只在同步调用原版闪避启动函数期间有效，不伪造 CombatTarget 对象。 */
static int dodge_x ,dodge_y ,dodge_direction ;
static uintptr_t dodge_install ,dodge_legacy ;
static uintptr_t dodge_resume ,dodge_failure ;
typedef int (__fastcall *Receiver)(void *, void *,void *);
static Receiver original_receiver;
static void *receiver_gateway;
static BYTE saved[10][6];
static bool omnidirectional_guard=true;
static uintptr_t guard_angle_accept ,guard_angle_reject ;
static bool modern_dodge=true;
static int dodge_distance=128;
/* 位移状态与按键锁分开：松开LT或切鼠标不会让已启动的直线闪避突然回到圆弧算法。 */
static struct { void *world;uint32_t actor;WorldPoint start;float dx,dy;unsigned frame;bool active; } dash;

/* 每个受击敌人分别计时，范围攻击可同时标记多个目标。句柄含代数。 */
enum { HIT_MARK_COUNT=64, HIT_MARK_MS=350 };
static struct {
    void *world;
    uint32_t player;
    struct { uint32_t enemy; ULONGLONG expires; } marks[HIT_MARK_COUNT];
    unsigned next;
} recent_hits;

static void mark_hit(void *player,uint32_t enemy)
{
    void *world=ReadPtr((void *)g_profile->world_global,0);
    uint32_t handle=Read32(player,0x14);
    if (!world || !handle || !enemy) return;
    if (world!=recent_hits.world || handle!=recent_hits.player) {
        memset(&recent_hits,0,sizeof recent_hits);
        recent_hits.world=world;
        recent_hits.player=handle;
    }
    ULONGLONG expires=GetTickCount64()+HIT_MARK_MS;
    for (unsigned i=0;i<HIT_MARK_COUNT;++i) {
        if (recent_hits.marks[i].enemy==enemy) {
            recent_hits.marks[i].expires=expires;
            return;
        }
    }
    unsigned slot=recent_hits.next++ % HIT_MARK_COUNT;
    recent_hits.marks[slot].enemy=enemy;
    recent_hits.marks[slot].expires=expires;
}

bool Guard_RecentlyHit(void *player,void *enemy)
{
    if (!recent_hits.world || ReadPtr((void *)g_profile->world_global,0)!=recent_hits.world ||
        Read32(player,0x14)!=recent_hits.player) return false;
    uint32_t handle=Read32(enemy,0x14);
    if (!handle) return false;
    ULONGLONG now=GetTickCount64();
    for (unsigned i=0;i<HIT_MARK_COUNT;++i)
        if (recent_hits.marks[i].enemy==handle) return recent_hits.marks[i].expires>now;
    return false;
}

static bool controlled(void *role)
{
    return role && role==Game_Player();
}

void Guard_Periodic(void *role,float amount)
{
    /* 原周期函数的其它分支还负责奔跑扣费和恢复，只替换防御分支中的这一次支出。
     * 原版的钳制及之后的体力阈值检查仍完整执行，不用每帧补回体力。 */
    if (charge_guard_on_hit && controlled(role) && Memory_Readable(role,0x21A) &&
        *((BYTE *)role+0x219)) amount=0.0f;
    ((Adjust)g_profile->stamina_adjust)(role, NULL,amount);
}

void Guard_RunCost(void *role,float amount)
{
    /* 只替换原奔跑支出调用；不再猜测战斗状态，原资格与其它恢复/消耗继续执行。 */
    if (free_run && controlled(role)) amount=0.0f;
    ((Adjust)g_profile->stamina_adjust)(role, NULL,amount);
}

static float stamina_per_hit(void *role,bool recovery)
{
    /* 正数以最大体力百分比计算；1250是12.50%，不是原周期倍率。
     * -1保留原周期默认；恢复-1跟随扣费设置。最大体力实时查询以跟随等级/属性。 */
    int value=recovery ? attack_hit_recovery:guard_hit_cost;
    if (recovery && value<0) value=guard_hit_cost;
    uintptr_t table=Read32(role,0);
    if (value>=0) {
        int maximum=((This0)(uintptr_t)Read32((void *)table,0x80))(role, NULL);
        return maximum>0 ? (float)maximum*(float)value/10000.0f:0.0f;
    }
    int unit=((This0)(uintptr_t)Read32((void *)table,0xA0))(role, NULL);
    return 2.0f*(float)unit;
}

int Guard_Hit(void *role,int index)
{
    int state=((This1)g_profile->guard_get)(role, NULL,index);
    if (!charge_guard_on_hit || !state || index!=0x6A || !controlled(role)) return state;
    /* 此调用点已经经过原版命中/来源资格，进入实际受击的防御处理。
     * 一个原生受击事件只执行一次：扣除原防御一个周期的 2×角色消耗值，
     * 不按伤害值比例另算、不按攻击动画或碰撞扫描次数重复扣。 */
    uintptr_t table=Read32(role,0);
    float cost=stamina_per_hit(role,false);
    ((Adjust)g_profile->stamina_adjust)(role, NULL,-cost);
    float stamina,threshold;
    uint32_t bits=Read32(role,g_profile->stamina_offset);memcpy(&stamina,&bits,4);
    bits=Read32((void *)g_profile->guard_threshold,0);memcpy(&threshold,&bits,4);
    if (stamina<threshold) {
        /* 与原周期扣费后的相同阈值、相同六参数 OFF 事件保持一致。
         * 后面的防御判定读取清理后的状态，归零后的受击由原版继续决定。 */
        ((RoleAction)(uintptr_t)Read32((void *)table,0x5C))(role, NULL,16,0,0,0,0,0);
    }
    Log_Write(ControllerText_Guard_HitStaminaChargedLog,
              (double)cost,(double)stamina,(unsigned)*((BYTE *)role+0x219));
    return ((This1)g_profile->guard_get)(role, NULL,index);
}

void Guard_RecoverHit(void *victim,void *attacker,float health_before,bool was_enemy)
{
    if (!was_enemy || !controlled(attacker) || !Memory_Readable(victim,g_profile->health_offset+4)) return;
    uint32_t handle=Read32(victim,0x14);
    if (Game_Resolve(handle)!=victim) return;
    uint32_t bits=Read32(victim,g_profile->health_offset);float health_after;
    memcpy(&health_after,&bits,4);
    /* 原回调返回“已处理”也可能是 miss，必须核对实际生命减少。
     * 致命一击同样可恢复；回血、格挡、无敌或攻击失败都不满足此条件。 */
    if (!(health_after<health_before)) return;
    /* 显示反馈只依赖真实扣血，即使设置为零恢复也要标记这次命中。 */
    if (RuntimeConfig_GetInt(CONFIG_ENEMY_OUTLINE) && isfinite(health_before) &&
        isfinite(health_after) && health_before>0) mark_hit(attacker,handle);
    float amount=stamina_per_hit(attacker,true);
    if (amount<=0) return;
    ((Adjust)g_profile->stamina_adjust)(attacker, NULL,amount);
    Log_Write(ControllerText_Guard_AttackHitStaminaRecoveredLog,
              (double)health_before,(double)health_after,(double)amount);
}

static int __fastcall receiver_hook(void *victim,void *unused,void *runtime)
{
    (void)unused;
    int64_t wrapper_perf=RuntimePerf_Begin();
    void *attacker=NULL,*scope=ReadPtr((void *)g_profile->world_global,0);
    bool was_enemy=false,player_hit=false;uint32_t victim_handle=0;float health_before=0;
    /* LT受击诊断只记录姿态、体力和反应，不改变格挡方向、穿防招式或硬直。 */
    bool diagnose=controlled(victim) && g_intent.layer==LAYER_GUARD && Memory_Readable(runtime,0x93);
    unsigned guard_before=diagnose ? *((BYTE *)victim+0x219):0;
    unsigned state_before=diagnose ? Read32(victim,0x73):0;
    unsigned facing_before=diagnose ? Read32(victim,0x14B):0;
    float stamina_before=0;
    if (diagnose) {uint32_t bits=Read32(victim,g_profile->stamina_offset);memcpy(&stamina_before,&bits,4);}
    if (Memory_Readable(runtime,0x93) && Memory_Readable(victim,g_profile->health_offset+4)) {
        /* 读取本次真实技能运行时的攻击者，不借用“最后打过此敌人”的残留字段。
         * 持续毒伤/环境扣血若不经过该攻击回调，不会给玩家错误回血。 */
        attacker=(void *)(uintptr_t)((This0)g_profile->runtime_owner)(runtime, NULL);
        void *method=ReadPtr(runtime,0x8F);
        bool attack_method=Memory_Readable(method,0x24) && (Read32(method,0x22)&0xFFFFu)==0;
        was_enemy=attack_method && controlled(attacker) && Game_Enemy(attacker,victim);
        /* 只记录敌人攻击当前玩家的事件。治疗、脚本效果及持续状态扣血不作为攻击命中。
         * 在调用原版前保存身份；原版可能使敌人死亡或切换场景，返回后不能重新猜攻击者。 */
        player_hit=attack_method && controlled(victim) && attacker && Game_Enemy(victim,attacker);
        victim_handle=Read32(victim,0x14);
        uint32_t bits=Read32(victim,g_profile->health_offset);memcpy(&health_before,&bits,4);
    }
    TargetHit target_hit=Target_BeginHit(victim,attacker,runtime,was_enemy);
    unsigned combat_state=player_hit ? Read32(victim,0x73):0;
    void *combat_active=player_hit ? ReadPtr(victim,g_profile->active_offset):NULL;
    int64_t native_perf=RuntimePerf_Begin();
    int result=original_receiver(victim, NULL,runtime);
    RuntimePerf_End(PERF_NATIVE_HIT,native_perf);
    /* 原回调可能死亡/换图；不能把旧场景的命中奖励加给新角色。 */
    if (scope==ReadPtr((void *)g_profile->world_global,0)) {
        Target_EndHit(&target_hit,health_before);
        if(player_hit && controlled(victim) && (combat_state!=Read32(victim,0x73) ||
            combat_active!=ReadPtr(victim,g_profile->active_offset))) {
            Target_Interrupted();Combat_Interrupted();
        }
        Guard_RecoverHit(victim,attacker,health_before,was_enemy);
        /* 原受击返回成功也可能是格挡或无敌，必须确认同一玩家生命实际减少。
         * 不因按着LT直接排除：体力不足或穿防时，原版确实造成伤害仍应反馈。
         * 不监听全局生命变化，异常状态的周期扣血不会反复触发；每次命中最大强度震动230毫秒。 */
        if(player_hit && controlled(victim) && Memory_Readable(victim,g_profile->health_offset+4) &&
           Game_Resolve(victim_handle)==victim && Read32(victim,0x14)==victim_handle &&
           g_input.connected && g_input.focused && RuntimeConfig_GetInt(CONFIG_RUMBLE)) {
            float health_after;uint32_t bits=Read32(victim,g_profile->health_offset);memcpy(&health_after,&bits,4);
            if(isfinite(health_before) && isfinite(health_after) && health_before>0 && health_after<health_before)
                Input_RumbleHit(230);
        }
        if (diagnose && controlled(victim) && Memory_Readable(victim,g_profile->health_offset+4)) {
            float after,stamina_after;uint32_t bits=Read32(victim,g_profile->health_offset);memcpy(&after,&bits,4);
            bits=Read32(victim,g_profile->stamina_offset);memcpy(&stamina_after,&bits,4);
            void *method=ReadPtr(runtime,0x8F);
            unsigned reaction=Memory_Readable(method,0x61) ? *((BYTE *)method+0x60):255;
            Log_Write(ControllerText_Guard_HitStateDiagnosticsLog,
                (double)health_before,(double)after,(double)stamina_before,(double)stamina_after,
                guard_before,(unsigned)*((BYTE *)victim+0x219),state_before,Read32(victim,0x73),facing_before,reaction,
                (int)Read32(runtime,0x2C),(int)Read32(runtime,0x30),(int)Read32(victim,0x2C),(int)Read32(victim,0x30));
        }
    }
    RuntimePerf_End(PERF_HIT,wrapper_perf);
    return result;
}

static void __fastcall periodic_hook(void *role,void *unused,float amount)
{ (void)unused;Guard_Periodic(role,amount); }
static void __fastcall run_hook(void *role,void *unused,float amount)
{ (void)unused;Guard_RunCost(role,amount); }
static int __fastcall hit_hook(void *role,void *unused,int index)
{ (void)unused;return Guard_Hit(role,index); }
static int __fastcall input_release_hook(void *role,void *unused,int index)
{
    (void)unused;
    /* 手柄自己发 ON/OFF；阻止原版“真实 Alt 没按→OFF”覆盖手柄状态。
     * 只隔离输入生产点，业务状态 Getter 和物理鼠标/键盘模式保持真实值。 */
    if (g_input.connected && g_input.focused && g_intent.layer!=LAYER_MOUSE &&
        g_intent.layer!=LAYER_NATIVE && g_intent.layer!=LAYER_NONE && controlled(role)) return 0;
    return ((This1)g_profile->guard_get)(role, NULL,index);
}

static int __declspec(noinline) __cdecl claim_full_guard(void *role)
{
    /* 只放宽当前玩家已有防御的角度，不给未防御角色免伤，也不接管敌人的防御。 */
    return omnidirectional_guard && controlled(role) && Memory_Readable(role,0x21A) &&
        *((BYTE *)role+0x219)!=0;
}
static void __declspec(naked) guard_angle_hook(void)
{
    /* 这里紧接原版cmp角度差,2。保存寄存器和标志，未接管时精确重放原jle分支。
     * 接管时落入已有格挡反应；后面的特殊招式反应3、硬直和资源规则仍由原版处理。 */
    __asm {
        pushfd
        pushad
        push esi
        call claim_full_guard
        add esp, 4
        test eax, eax
        jz original_angle
        popad
        popfd
        jmp dword ptr [guard_angle_accept]
    original_angle:
        popad
        popfd
        jle reject_angle
        jmp dword ptr [guard_angle_accept]
    reject_angle:
        jmp dword ptr [guard_angle_reject]
    }
}

static int __declspec(noinline) __cdecl claim_dodge(void *role)
{
    return modern_dodge && dodge_request && role==dodge_actor && controlled(role);
}

static void __declspec(naked) dodge_hook(void)
{
    /* 拦截点前原版已检查冷却、硬直、活动技能和动作资格。
     * 保存所有寄存器和标志后询问来源；非手柄路径重放原来的空目标分支及压栈。
     * 手柄路径只安装三个方向标量，然后回原版成功/失败、碰撞和位移状态机。 */
    __asm {
        pushfd
        pushad
        push esi
        call claim_dodge
        add esp, 4
        test eax, eax
        jz original_dodge
        popad
        popfd
        push ebx
        push dword ptr [dodge_direction]
        push dword ptr [dodge_y]
        push dword ptr [dodge_x]
        push 17h
        mov ecx, esi
        call dword ptr [dodge_install]
        jmp dword ptr [dodge_resume]
    original_dodge:
        popad
        popfd
        test edi, edi
        jz failed_dodge
        push edi
        push esi
        jmp dword ptr [dodge_legacy]
    failed_dodge:
        jmp dword ptr [dodge_failure]
    }
}

static bool owns_dash(void *role)
{
    return dash.active && role && dash.actor==Read32(role,0x14) && controlled(role) &&
        dash.world==ReadPtr((void *)g_profile->world_global,0);
}

static bool clear_cell(void *role,int x,int y)
{
    void *map=ReadPtr(role,0x6F);
    if (!Memory_Readable(map,0x18) || !((This2)g_profile->map_bounds)(map, NULL,x,y)) return false;
    unsigned width=Read32(map,8);
    if (!width || width>65536 || x<0 || y<0) return false;
    uint64_t index=(uint64_t)(unsigned)y*width+(unsigned)x;
    if (index>0xFFFFFFFFu/19u) return false;
    BYTE *cells=(BYTE *)ReadPtr(map,0x14);if (!cells) return false;
    BYTE *cell=cells+(size_t)index*19;
    if (!Memory_Readable(cell,19)) return false;
    /* 和原版一样询问地形通行资格；先拒绝占用，防止grid_commit偷偷找旁边的空格绕路。 */
    if (!((This1)g_profile->cell_passable)(cell, NULL,*((BYTE *)role+0x62))) return false;
    unsigned occupied=Read32(cell,0xA)&0xFFFFu;
    return occupied==0xFFFFu || occupied==(Read32(role,0x14)&0xFFFFu);
}

static bool dash_step(void *role,WorldPoint next)
{
    typedef WorldPoint *(__cdecl *Grid)(WorldPoint *,const WorldPoint *);
    Grid convert=(Grid)g_profile->world_to_grid;
    WorldPoint before={(int)Read32(role,0x2C),(int)Read32(role,0x30)},a,b;
    convert(&a,&before);convert(&b,&next);
    if (!clear_cell(role,b.x,b.y)) return false;
    /* 斜向跨格时两个相邻侧格也必须可通行，避免从两面墙夹出的角落穿过去。 */
    if (a.x!=b.x && a.y!=b.y && (!clear_cell(role,a.x,b.y) || !clear_cell(role,b.x,a.y))) return false;
    if (!((This3)g_profile->grid_commit)(role, NULL,b.x,b.y,NULL)) return false;
    /* 原版提交网格负责占用表，原版位置setter负责当前/上一位置和画面对象。两者都要调用。 */
    ((This2)(uintptr_t)Read32(ReadPtr(role,0),8))(role, NULL,next.x,next.y);
    return true;
}

static int __fastcall dodge_init_hook(void *role,void *unused)
{
    (void)unused;
    if (!claim_dodge(role)) {
        if (controlled(role)) dash.active=false;
        int result=((This0)g_profile->dodge_init)(role, NULL);
        if (result && controlled(role)) Combat_DodgeStarted(role);
        return result;
    }
    memset(&dash,0,sizeof dash);
    dash.world=ReadPtr((void *)g_profile->world_global,0);dash.actor=Read32(role,0x14);
    dash.start.x=(int)Read32(role,0x2C);dash.start.y=(int)Read32(role,0x30);
    Control_WorldDirection(g_intent.lx,g_intent.ly,&dash.dx,&dash.dy);
    WorldPoint probe={dash.start.x+(int)lroundf(dash.dx*256),dash.start.y+(int)lroundf(dash.dy*256)};
    ((This2)g_profile->facing_point)(role, NULL,(int)(uintptr_t)&probe,(int)(uintptr_t)&dash.start);
    /* 仍使用原版闪避状态和效果开关，只替换八个逻辑更新周期内的直线位移。 */
    Write32(role,g_profile->dodge_counter_offset,8);dash.active=true;
    Combat_DodgeStarted(role);
    ((This4)g_profile->role_effect)(role, NULL,0x66,1,1,0);
    return 1;
}

static void __fastcall dodge_motion_hook(void *role,void *unused)
{
    (void)unused;
    if (!owns_dash(role)) {((This0)g_profile->dodge_motion)(role, NULL);return;}
    ++dash.frame;
    WorldPoint current={(int)Read32(role,0x2C),(int)Read32(role,0x30)};
    WorldPoint goal={dash.start.x+(int)lroundf(dash.dx*dodge_distance*dash.frame/8.0f),
                     dash.start.y+(int)lroundf(dash.dy*dodge_distance*dash.frame/8.0f)};
    float length=hypotf((float)(goal.x-current.x),(float)(goal.y-current.y));
    unsigned pieces=(unsigned)ceilf(length/8.0f);if (!pieces) pieces=1;
    bool blocked=false;
    /* 不只检查终点：每八个世界单位检查一次，长距离也不能越过中间墙体或敌人。 */
    for (unsigned i=1;i<=pieces;++i) {
        WorldPoint next={current.x+(int)lroundf((goal.x-current.x)*(float)i/pieces),
                         current.y+(int)lroundf((goal.y-current.y)*(float)i/pieces)};
        if (!dash_step(role,next)) {blocked=true;break;}
    }
    unsigned left=8-dash.frame;Write32(role,g_profile->dodge_counter_offset,left);
    if (left==4 || blocked || !left) ((This4)g_profile->role_effect)(role, NULL,0x66,0,0,0);
    if (blocked || !left) {
        dash.active=false;
        /* 位移结束发原版idle事件，不直接改状态编号；动画收尾和其它副作用仍由原版处理。 */
        ((This4)g_profile->install_state)(role, NULL,1,0,0,0);
        Log_Write(ControllerText_Dodge_FinishedLog,(int)Read32(role,0x2C),
                  (int)Read32(role,0x30),blocked ? ControllerText_Dodge_StoppedByCollisionReason:ControllerText_Dodge_ConfiguredDistanceReachedReason);
    }
}

void Guard_Reset(void)
{
    dodge_latched=false;dodge_request=false;dodge_actor=NULL;dodge_retries=0;
}

void Guard_Update(void *role)
{
    if (!installed || !controlled(role) || (g_intent.layer!=LAYER_GUARD &&
        g_intent.layer!=LAYER_DUAL && g_intent.layer!=LAYER_ACTION_MENU)) {Guard_Reset();return;}
    if (!*((BYTE *)role+0x219) && ((This0)g_profile->guard_check)(role, NULL)) {
        /* 读取权威状态，资格和延迟仍交给原生事件，不直接写防御字节。 */
        WorldPoint origin={(int)Read32(role,0x2C),(int)Read32(role,0x30)},point=origin;
        unsigned facing=Read32(role,0x14B),directions=Read32(role,0x2BF)==16 ? 16:8;
        /* 原事件会取鼠标点转向；把本次手柄防御绑定到事件前的角色朝向，同帧用原生接口恢复。
         * 通过原方向换算反查角度，不猜各角色8向/16向编号，也不直接写朝向字段。 */
        for (unsigned i=0;i<directions;++i) {
            float angle=i*6.28318530718f/directions;
            WorldPoint probe={origin.x+(int)lroundf(cosf(angle)*256),origin.y+(int)lroundf(sinf(angle)*256)};
            if ((unsigned)((This2)g_profile->facing_direction)(role, NULL,(int)(uintptr_t)&probe,(int)(uintptr_t)&origin)==facing) {
                point=probe;break;
            }
        }
        void *root=ReadPtr((void *)g_profile->world_global,0);
        ((This4)g_profile->submit)(ReadPtr(root,0x30), NULL,16,1,0,0);
        if (*((BYTE *)role+0x219) && (point.x!=origin.x || point.y!=origin.y))
            ((This2)g_profile->facing_point)(role, NULL,(int)(uintptr_t)&point,(int)(uintptr_t)&origin);
    }
    /* 双扳机独立组合和动作菜单只维护防御，左杆不得同时抢为单LT闪避。 */
    if (g_intent.layer==LAYER_ACTION_MENU || g_intent.layer==LAYER_DUAL) {dodge_retries=0;return;}
    bool stick=g_intent.lx!=0 || g_intent.ly!=0;
    if (!stick) {dodge_latched=false;dodge_retries=0;return;}
    if (!dodge_latched) {dodge_latched=true;dodge_retries=5;}
    if (!dodge_retries) return;
    --dodge_retries;
    float dx,dy;Control_WorldDirection(g_intent.lx,g_intent.ly,&dx,&dy);
    WorldPoint origin={(int)Read32(role,0x2C),(int)Read32(role,0x30)};
    WorldPoint point={origin.x+(int)lroundf(dx*256.0f),origin.y+(int)lroundf(dy*256.0f)};
    typedef int (__cdecl *Direction)(const WorldPoint *,const WorldPoint *);
    dodge_x=point.x;dodge_y=point.y;dodge_direction=((Direction)g_profile->direction8)(&point,&origin);
    dodge_actor=role;dodge_request=true;
    Combat_PrepareDodge(role);
    int result=((This0)g_profile->dodge_start)(role, NULL);
    Combat_FinishDodgeAttempt();
    dodge_request=false;dodge_actor=NULL;
    if (result) {
        dodge_retries=0;
        Log_Write(ControllerText_Dodge_NativeStartSucceededLog,
                  point.x,point.y,dodge_direction);
    }
}

bool Guard_IsDodging(void *role)
{
    /* 角色状态17是原版闪避。调用者传当前有效玩家，不依据已失效的旧角色/世界缓存。
     * 本方法只在存在配置候选或待确认代数时查询，不增加普通帧的玩家解析开销。 */
    return role && Memory_Readable(role,0x77) && Read32(role,0x73)==0x17;
}

void Guard_SyncSettings(const PadInput *input,unsigned *applied_generation)
{
    if (!input || !applied_generation) return;
    if (RuntimeConfig_HasPending()) {
        void *role=Game_Player();
        /* 松开按键不是动作结束：闪避可能仍在移动且没有ActiveRuntime，必须单独判断。 */
        bool idle=!input->buttons && !input->lt && !input->rt &&
            (!role || !ReadPtr(role,g_profile->active_offset)) && !Guard_IsDodging(role);
        (void)RuntimeConfig_ApplyFrame(idle);
    }
    unsigned generation=RuntimeConfig_Current()->generation;
    /* Guard暂缓接收时不消费代数，后续帧继续确认；没有变化的正常帧不重复应用。 */
    if (generation!=*applied_generation && Guard_ApplySettings()) *applied_generation=generation;
}

bool Guard_ApplySettings(void)
{
    charge_guard_on_hit=RuntimeConfig_GetInt(CONFIG_CHARGE_GUARD)!=0;
    omnidirectional_guard=RuntimeConfig_GetInt(CONFIG_OMNI_GUARD)!=0;
    free_run=RuntimeConfig_GetInt(CONFIG_FREE_RUN)!=0;
    guard_hit_cost=RuntimeConfig_GetInt(CONFIG_GUARD_MODE) ? RuntimeConfig_GetInt(CONFIG_GUARD_PERCENT):-1;
    attack_hit_recovery=RuntimeConfig_GetInt(CONFIG_RECOVERY_MODE) ? RuntimeConfig_GetInt(CONFIG_RECOVERY_PERCENT):-1;
    bool next_directional=RuntimeConfig_GetInt(CONFIG_DIRECTIONAL_DODGE)!=0;
    int next_distance=RuntimeConfig_GetInt(CONFIG_DODGE_DISTANCE);
    /* 普通字段可以接收；确有运动参数变化才解析玩家。已切图/换角色/中断的旧dash不再阻塞。
     * 即使别的调用者错误地提前提交快照，此处也拒绝半程改参数并返回未完成。 */
    if ((modern_dodge!=next_directional || dodge_distance!=next_distance) && Guard_IsDodging(Game_Player()))
        return false;
    modern_dodge=next_directional;dodge_distance=next_distance;
    return true;
}

bool Guard_Initialize(void)
{
    if (installed) return true;
    Guard_ApplySettings();
    Log_Write(ControllerText_Guard_ChargeOnHitConfigLog,charge_guard_on_hit ? 1u:0u);
    Log_Write(ControllerText_Guard_RunWithoutCostConfigLog,free_run ? 1u:0u);
    Log_Write(ControllerText_Guard_OmnidirectionalConfigLog,omnidirectional_guard ? 1u:0u);
    Log_Write(ControllerText_Dodge_DirectionAndDistanceConfigLog,modern_dodge ? 1u:0u,dodge_distance);
    if (guard_hit_cost>=0) Log_Write(ControllerText_Guard_PercentCostConfigLog,guard_hit_cost/100,guard_hit_cost%100);
    else Log_Write(ControllerText_Guard_OriginalCostConfigLog );
    if (attack_hit_recovery>=0) Log_Write(ControllerText_Guard_PercentRecoveryConfigLog,attack_hit_recovery/100,attack_hit_recovery%100);
    else Log_Write(ControllerText_Guard_RecoveryMatchesCostConfigLog );
    uintptr_t targets[10]={g_profile->guard_periodic_call,g_profile->guard_hit_call,
                         g_profile->guard_input_release_call,g_profile->guard_run_call,g_profile->dodge_gate,g_profile->hit_receiver,g_profile->dodge_init_call,g_profile->dodge_motion_call,g_profile->guard_angle_gate,g_profile->combo_reset_call};
    uintptr_t replacements[10]={(uintptr_t)periodic_hook,(uintptr_t)hit_hook,
                              (uintptr_t)input_release_hook,(uintptr_t)run_hook,(uintptr_t)dodge_hook,(uintptr_t)receiver_hook,(uintptr_t)dodge_init_hook,(uintptr_t)dodge_motion_hook,(uintptr_t)guard_angle_hook,(uintptr_t)Combat_ComboResetHook};
    uintptr_t callees[10]={g_profile->stamina_adjust,g_profile->guard_get,g_profile->guard_get,g_profile->stamina_adjust,0,0,g_profile->dodge_init,g_profile->dodge_motion,0,g_profile->combo_reset_query};
    for (unsigned i=0;i<10;++i) {
        unsigned size=(i==4 || i==5 || i==8) ? 6:5;
        if (!Memory_Readable((void *)targets[i],size)) return false;
        memcpy(saved[i],(void *)targets[i],size);
        if (i<4 || i==6 || i==7 || i==9) {
            int32_t displacement;memcpy(&displacement,saved[i]+1,4);
            if (saved[i][0]!=0xE8 || targets[i]+5+displacement!=callees[i]) return false;
        } else if (i==4) {
            if (memcmp(saved[i],"\x85\xFF\x74\x6A\x57\x56",6)) return false;
        } else if(i==8) {
            if (saved[i][0]!=0x0F || saved[i][1]!=0x8E) return false;
            int32_t relative;memcpy(&relative,saved[i]+2,4);
            guard_angle_accept=targets[i]+6;guard_angle_reject=targets[i]+6+relative;
        } else if (memcmp(saved[i],"\x64\xA1\x00\x00\x00\x00",6)) return false;
    }
    /* 受击函数头第一条完整指令没有相对引用，复制到网关后跳回 +6 即可。
     * 与上面的闪避短跳转不同，不能把两种覆盖方式混用。 */
    receiver_gateway=VirtualAlloc(NULL,11,MEM_COMMIT|MEM_RESERVE,PAGE_EXECUTE_READWRITE);
    if (!receiver_gateway) return false;
    BYTE gateway_bytes[11];memcpy(gateway_bytes,saved[5],6);gateway_bytes[6]=0xE9;
    int32_t back=(int32_t)(g_profile->hit_receiver+6-(uintptr_t)receiver_gateway-11);
    memcpy(gateway_bytes+7,&back,4);
    if (!Memory_Patch(receiver_gateway,gateway_bytes,11)) {
        VirtualFree(receiver_gateway,0,MEM_RELEASE);receiver_gateway=NULL;return false;
    }
    original_receiver=(Receiver)receiver_gateway;
    dodge_install=g_profile->install_state;dodge_legacy=g_profile->dodge_legacy;
    dodge_resume=g_profile->dodge_resume;dodge_failure=g_profile->dodge_failure;
    for (unsigned i=0;i<10;++i) {
        BYTE bytes[6]={(i==4 || i==5 || i==8) ? 0xE9:0xE8,0,0,0,0,0x90};
        int32_t displacement=(int32_t)(replacements[i]-targets[i]-5);
        memcpy(bytes+1,&displacement,4);
        if (!Memory_Patch((void *)targets[i],bytes,(i==4 || i==5 || i==8) ? 6:5)) {
            while (i) {--i;Memory_Patch((void *)targets[i],saved[i],(i==4 || i==5 || i==8) ? 6:5);}
            VirtualFree(receiver_gateway,0,MEM_RELEASE);receiver_gateway=NULL;original_receiver=NULL;
            Log_Write(ControllerText_Guard_HooksInstallFailedLog);return false;
        }
    }
    installed=true;
    Log_Write(ControllerText_Guard_HooksInstalledLog);
    return true;
}

void Guard_Shutdown(void)
{
    memset(&recent_hits,0,sizeof recent_hits);
    if (!installed) return;
    uintptr_t targets[10]={g_profile->guard_periodic_call,g_profile->guard_hit_call,
                         g_profile->guard_input_release_call,g_profile->guard_run_call,g_profile->dodge_gate,g_profile->hit_receiver,g_profile->dodge_init_call,g_profile->dodge_motion_call,g_profile->guard_angle_gate,g_profile->combo_reset_call};
    uintptr_t replacements[10]={(uintptr_t)periodic_hook,(uintptr_t)hit_hook,
                              (uintptr_t)input_release_hook,(uintptr_t)run_hook,(uintptr_t)dodge_hook,(uintptr_t)receiver_hook,(uintptr_t)dodge_init_hook,(uintptr_t)dodge_motion_hook,(uintptr_t)guard_angle_hook,(uintptr_t)Combat_ComboResetHook};
    bool receiver_removed=false;
    for (unsigned i=0;i<10;++i) {
        BYTE expected[6]={(i==4 || i==5 || i==8) ? 0xE9:0xE8,0,0,0,0,0x90};
        int32_t displacement=(int32_t)(replacements[i]-targets[i]-5);
        memcpy(expected+1,&displacement,4);
        unsigned size=(i==4 || i==5 || i==8) ? 6:5;
        if (Memory_Readable((void *)targets[i],size) && !memcmp((void *)targets[i],expected,size)) {
            bool removed=Memory_Patch((void *)targets[i],saved[i],size);
            if(i==5) receiver_removed=removed;
        }
    }
    if (receiver_removed) {VirtualFree(receiver_gateway,0,MEM_RELEASE);receiver_gateway=NULL;original_receiver=NULL;}
    installed=false;dash.active=false;Guard_Reset();
}
