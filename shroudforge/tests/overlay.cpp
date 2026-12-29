// Standalone test executable. No game code or Vulkan instance.
#include <windows.h>
#include "shroudforge_mod_native.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <filesystem>
#define CHECK(x) do { if(!(x)){std::fprintf(stderr,"FAIL line %d: %s (%lu)\n",__LINE__,#x,GetLastError());std::exit(1);}}while(0)
static ShroudforgeNativeLifecycleFactory factory;
static uint32_t reg(const ShroudforgeModHost*,const char*,ShroudforgeNativeFunction f, void* ctx){return f&&ctx;}
static uint32_t bindFactory(const ShroudforgeModHost*,ShroudforgeNativeLifecycleFactory f){CHECK(f&&!factory);factory=f;return 1;}
static void logger(void*,SFNativeLogLevelV1,const uint8_t* v,uint32_t n){std::printf("%.*s\n",(int)n,v);}
static unsigned cameraStatus=1, cameraReads=0;
static double pinX=4012, normW=1;
static uint32_t camera(const ShroudforgeModHost*,double* data,size_t n){
    CHECK(n==9); ++cameraReads;
    const double sample[]={pinX,512,3888,0,0,0,normW,1.1,1.8};
    if(cameraStatus==1)memcpy(data,sample,sizeof(sample)); return cameraStatus;
}
struct Module {
    ShroudforgeModHost m{};
    HMODULE lib{};
    SFNativeHostV1 h{};
    SFNativePluginV1 p{};
    void stage(const wchar_t* path, const char* owner) {
        auto file=std::filesystem::canonical(path);
        lib=LoadLibraryExW(file.c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);CHECK(lib);
        auto init=reinterpret_cast<ShroudforgeModNativeInitFunction>(GetProcAddress(lib,SHROUDFORGE_MOD_NATIVE_INIT_EXPORT));CHECK(init);
        m.read_local_camera=camera;m.size=sizeof(m);m.mod_id=owner;m.abi_version=SHROUDFORGE_MOD_NATIVE_ABI_VERSION;
        m.register_function=reg;m.register_lifecycle=bindFactory;factory=nullptr;
        CHECK(init(&m)==1&&factory);CHECK(!factory(1,sizeof(p),&p));
        h.struct_size=sizeof(h);h.abi_version=SF_NATIVE_HOST_ABI_V1;h.package_context=this;
        h.package_id_utf8=reinterpret_cast<const uint8_t*>(owner);h.package_id_length=uint32_t(strlen(owner));h.package_generation=13;h.log=logger;
        h.process_target=SF_NATIVE_TARGET_CLIENT;
    }
    void end(){CHECK(!p.stop(p.plugin_context,&h)&&!p.shutdown(p.plugin_context,&h));}
};

#include "graphics/render_overlay.h"
#include <fstream>
#include "graphics/validate_overlay_shader.h"
#include <set>
#include <nlohmann/json.hpp>
namespace fs=std::filesystem;
using Status=SFNativeStatusV1;
namespace MapRuntime {
SnapshotStore& CapturedFrames(){ static SnapshotStore store; return store; }
}
namespace OverlayRuntime {
// Fixture state before a GPU device exists. The registry and all its callbacks are real.
SFOverlayStatusV1 GraphicsStatus(){return {sizeof(SFOverlayStatusV1),1,3};}
}
static fs::path home;
static std::string values;
static std::set<std::string> reads;
static uint64_t owner;
static unsigned mask,keys,revoked,drained;
static Status mapStatus; static bool brokenMap, denyOverlay;
static Status settings(void*,uint8_t* out,uint32_t n,uint32_t* needed){
    *needed=uint32_t(values.size());if(n<*needed)return SF_NATIVE_STATUS_BUFFER_TOO_SMALL;
    memcpy(out,values.data(),*needed);return SF_NATIVE_STATUS_OK;
}
static Status asset(void*,const uint8_t* q,uint32_t len,uint8_t* out,uint32_t n,uint32_t* needed){
    std::string name((const char*)q,len);fs::path p(name);
    CHECK(!p.is_absolute()&&!p.has_root_name()&&name.find("..")==std::string::npos);
    std::ifstream in(home/p,std::ios::binary|std::ios::ate);if(!in)return SF_NATIVE_STATUS_UNAVAILABLE;
    CHECK(in.tellg()>=0&&in.tellg()<=SF_NATIVE_MAX_ASSET_BYTES);
    *needed=uint32_t(in.tellg());if(n<*needed)return SF_NATIVE_STATUS_BUFFER_TOO_SMALL;
    reads.insert(name);in.seekg(0);CHECK(in.read((char*)out,*needed));return SF_NATIVE_STATUS_OK;
}
static bool toggle=false,display=false;
static unsigned pressed=0;
static Status key(void*,const uint8_t* bytes,uint32_t length,uint32_t n,SFKeybindStateV1* out){
    CHECK(n>=sizeof(*out));*out={};out->size=sizeof(*out);++keys;
    if(toggle && std::string((const char*)bytes,length)=="toggle_key"){++pressed;out->flags=SF_KEYBIND_PRESSED;}
    return SF_NATIVE_STATUS_OK;
}
static Status query(void*,const uint8_t* s,uint32_t len,uint32_t version,uint32_t cap,void* out){
    std::string name((const char*)s,len);
    if(name=="shroudforge.map"){CHECK(version==1);if(mapStatus)return mapStatus;
        if(brokenMap)return SF_NATIVE_STATUS_OK;mask|=1;}
    else if(name=="shroudforge.overlay"){CHECK(version==3);if(denyOverlay)return SF_NATIVE_STATUS_UNAVAILABLE;mask|=2;}
    else if(name==SF_NATIVE_SERVICE_KEYBINDS_V1){CHECK(version==1&&cap==sizeof(SFKeybindServiceV1));
        *static_cast<SFKeybindServiceV1*>(out)={cap,1,nullptr,key};mask|=4;return SF_NATIVE_STATUS_OK;}
    else return SF_NATIVE_STATUS_UNKNOWN_SERVICE;
    return Status(OverlayRuntime::Services().Query(owner,name,version,cap,out));
}
static Status revoke(void*,uint64_t gen){CHECK(gen==13);++revoked;return Status(OverlayRuntime::Services().Revoke(owner));}
static Status drain(void*,uint64_t gen,uint32_t wait){CHECK(gen==13);++drained;return Status(OverlayRuntime::Services().Drain(owner,wait));}
static unsigned terrain,draws,fogs; static uint64_t shape;
static float centerX;
static int32_t programs(void*,uint64_t id,const SFOverlayProgramCommandV1* cmd,uint32_t n){
 CHECK(id==owner);draws+=n;
 for(uint32_t i=0;i<n;++i){
   const auto& d=cmd[i];
   shape=(shape*1315423911ULL)^d.shader.program_id^uint64_t(d.x+1)*137^uint64_t(d.y+1)*71;
   for(unsigned t=0;t<d.texture_count;++t){
     auto& a=d.textures[t]; shape=shape*33+a.resource_id+a.revision;
     if(a.resource_id==0x4d4d464f47000001ULL){++fogs; CHECK(a.width==1024&&a.height==1024&&a.rgba);}
   }
 }
 for(uint32_t i=0;i<n;++i)if(cmd[i].shader.program_id==0x4d4d000000000001ULL){
    ++terrain;CHECK(cmd[i].constant_bytes>=48);
    memcpy(&centerX,static_cast<const unsigned char*>(static_cast<const void*>(cmd[i].constants))+32,4);
    CHECK(cmd[i].texture_count>=1 && cmd[i].textures && cmd[i].textures->width>=1024);
    CHECK(cmd[i].x>1000&&cmd[i].y>=0&&cmd[i].x+cmd[i].width<=1920&&cmd[i].constant_bytes>0);
 }return 0;
}

#include "profiles/read_hud_capture_profile.h"
#include <atomic>
namespace MapRuntime {
using HudProfile=KfcRuntimeCompatibility::HudCaptureProfile;
std::atomic<std::shared_ptr<const HudProfile>> hud_profile;
std::atomic<bool> hud_active{true},accepting{true};
std::atomic<std::uint64_t> observation{},display_input{},capture_generation{};
std::uint64_t source_session{},next_generation{},last_fog{},last_remote{},last_world{},last_clock{},last_weather{};
std::vector<SFMapMarkerV1> pings;
std::recursive_mutex control_mutex, transient_mutex;
auto& store=CapturedFrames();
static std::uint64_t CurrentScreen(std::uint64_t now, bool display) {
    const auto profile = hud_profile.load();
    auto value = observation.load();
    if (display && !value) value = display_input.load();
    const auto at = value >> 8;
    return profile && hud_active && now >= at && now - at <= profile->maximum_age_ms ? value & 255 : 0;
}
bool HudKnown(std::uint64_t now) { return CurrentScreen(now, true) != 0; }
bool HudInputAllowed(std::uint64_t now) {
    const auto profile = hud_profile.load();
    return !hud_active || (profile && CurrentScreen(now, false) == profile->gameplay_screen);
}
bool HudGameplay(std::uint64_t now) {
    const auto profile = hud_profile.load();
    return profile && CurrentScreen(now, true) == profile->gameplay_screen;
}
void UpdateCaptureSession(std::uint64_t session,bool gameplay,bool menu,bool focused) {
    std::lock_guard control(control_mutex);
    if (!accepting.load()) return;
    // Render frames resample display visibility at submission. The acquired
    // service frame must never grant controls from display-only evidence.
    gameplay = gameplay && HudInputAllowed(GetTickCount64());
    if (source_session != session) {
        capture_generation.store(0); source_session=session;
        const auto next=session ? ++next_generation : 0;
        store.SetSession(next,gameplay,menu,focused,GetTickCount64());
        std::lock_guard transient(transient_mutex); pings.clear();
        capture_generation.store(next);
        last_fog=last_remote=last_world=last_clock=last_weather=0;
    } else store.SetSession(capture_generation.load(),gameplay,menu,focused,GetTickCount64());
}
}
static void draw(bool expected, const char* text) {
 const auto now=GetTickCount64();
 SFOverlayEncoderV3 enc{};
 auto& base=enc.base.base;base.size=sizeof(enc);base.version=3;base.device_generation=17;
 base.draw_rectangles=[](void*,uint64_t,const SFOverlayRectangleV1*,uint32_t n){draws+=n;return 0;};
 base.draw_textures=[](void*,uint64_t,const SFOverlayTextureCommandV1*,uint32_t n){draws+=n;return 0;};
 enc.base.draw_textures_v2=[](void*,uint64_t,const SFOverlayTextureCommandV2*,uint32_t n){draws+=n;return 0;};
 enc.draw_programs=programs;
 SFOverlayFrameV3 target{};target.diffuse_white_nits=203;
 terrain=draws=fogs=0;shape=0;
 struct {MapRuntime::FrameLease map;} context{MapRuntime::CapturedFrames().Acquire(0,now)};
 if(display) {
    if(context.map.frame.supported_features&SF_MAP_FEATURE_HUD){
        context.map.frame.state_flags&=~(SF_MAP_STATE_GAMEPLAY|SF_MAP_STATE_MENU);
        if(MapRuntime::HudKnown(context.map.frame.now_ms))context.map.frame.state_flags|=MapRuntime::HudGameplay(context.map.frame.now_ms)?SF_MAP_STATE_GAMEPLAY:SF_MAP_STATE_MENU;
    }
 }
 CHECK(OverlayRuntime::Services().Dispatch(1920,1080,now,17,base,display ? &context.map.frame : nullptr,target));
 printf("%s terrain=%u draws=%u cameraReads=%u\n",text,terrain,draws,cameraReads);
 CHECK(terrain==(expected?1u:0u)); CHECK(expected?draws>1:draws==0);
}
int wmain(int argc,wchar_t**argv){
    CHECK(argc==4);bool before=std::wstring(argv[3])==L"baseline";home=fs::canonical(argv[1]);
    nlohmann::json v=nlohmann::json::object(),ext;std::ifstream(home/L"extended.mod.json")>>ext;
    for(auto& [k,r]:ext.at("settings").items())v[k]=r.at("value");values=v.dump();
    Module m;m.stage(argv[2],"minimap_mod");
    auto& h=m.h;h.read_asset=asset;h.read_settings_json=settings;h.query_service=query;h.revoke_services=revoke;h.drain_services=drain;
    auto ctx=m.p.plugin_context;owner=OverlayRuntime::Services().Open("minimap_mod",13);
    std::wstring mode(argv[3]);
    const bool independent=mode.starts_with(L"missing");
    mapStatus=SF_NATIVE_STATUS_ABI_MISMATCH;
    CHECK(m.p.initialize(ctx,&h)==SF_NATIVE_STATUS_UNAVAILABLE&&mask==0);
    brokenMap=true;mapStatus=0;
    CHECK(m.p.initialize(ctx,&h)==SF_NATIVE_STATUS_UNAVAILABLE&&mask==0);
    brokenMap=false;mapStatus=SF_NATIVE_STATUS_UNAVAILABLE;
    m.m.read_local_camera=nullptr;
    CHECK(m.p.initialize(ctx,&h)==SF_NATIVE_STATUS_UNAVAILABLE&&mask==0);
    m.m.read_local_camera=camera;denyOverlay=true;
    CHECK(m.p.initialize(ctx,&h)==SF_NATIVE_STATUS_UNAVAILABLE&&mask==0);
    denyOverlay=false;
    mapStatus=independent?std::stoi(mode.substr(7)):0;
    CHECK(!m.p.initialize(ctx,&h));CHECK(mask==(independent?6u:7u));
    CHECK(reads.contains("shroudforge/minimap_terrain.frag.spv")&&reads.contains("shroudforge/minimap_effects.frag.spv"));
    for(auto& path:reads)if(path.ends_with(".spv")){
        std::ifstream in(home/path,std::ios::binary|std::ios::ate);CHECK(in&&in.tellg()>0&&in.tellg()%4==0);
        std::vector<uint32_t> words(size_t(in.tellg())/4);in.seekg(0);CHECK(in.read((char*)words.data(),words.size()*4));
        CHECK(OverlayRuntime::ValidateOverlayFragment(words));
    }
    auto& store=MapRuntime::CapturedFrames();
    if (independent){
        store.Disable();
        auto sample=[&](unsigned status){cameraStatus=status;CHECK(!m.p.update(ctx,&h,33333));};
        sample(4);draw(false,"outside a world");
        sample(1);auto n=cameraReads;draw(true,"camera only");CHECK(n==cameraReads&&centerX==4012);
        pinX=4055;sample(1);draw(true,"moving camera");CHECK(centerX==4055);
        for(unsigned fail=2;fail<=8;++fail){
            sample(1);sample(fail);draw(false,"clear on every failed read");
        }
        sample(1);Sleep(225);draw(false,"expired sample");
        pinX=0;sample(1);draw(false,"invalid position");
        pinX=4080;normW=0;sample(1);draw(false,"invalid orientation");
        normW=1;sample(1);draw(true,"new camera");CHECK(centerX==4080);
        store.SetSession(1,false,true,true,GetTickCount64());draw(false,"never override menu");
        store.SetAdmission(SF_MAP_FEATURE_HUD);draw(false,"never override no-session");
        store.Disable();
        v["render_camera_fallback"]=false;values=v.dump();
        for(int i=0;i<36;++i)sample(1);
        auto count=cameraReads;sample(1);draw(false,"camera opted out");CHECK(count==cameraReads);
        v["render_camera_fallback"]=true;values=v.dump();
        for(int i=0;i<36;++i)sample(1);
        draw(true,"camera restored");sample(4);draw(false,"logout");
        m.end();CHECK(revoked&&drained);
        printf("PASS real Minimap fallback start, draw, expiry, logout and drain with map status %d, overlay v3 and keybinds.\n",int(mapStatus));
        return 0;
    }
    store.SetAdmission(SF_MAP_FEATURE_HUD|SF_MAP_FEATURE_PLAYER|SF_MAP_FEATURE_ENVIRONMENT|SF_MAP_FEATURE_WORLD|SF_MAP_FEATURE_MARKERS|SF_MAP_FEATURE_CLOCK|SF_MAP_FEATURE_WEATHER|SF_MAP_FEATURE_FOG);
    auto tick=[&](uint64_t gen,bool play=true,bool menu=false,bool focus=true){
      store.SetSession(gen,play,menu,focus,GetTickCount64());CHECK(!m.p.update(ctx,&h,33333));
    };
    tick(0,false);draw(false,"no session");
    tick(2,false,true);draw(false,"menu");
    tick(2);draw(!before,"gameplay, map missing, independent local camera");
    if (!before) {
        CHECK(centerX==4012 && cameraReads==1);
        cameraStatus=5; tick(2);draw(true,"same world short busy");
        Sleep(270); draw(false,"expired local sample");
        cameraStatus=1;tick(2);draw(true,"camera recovered");
        cameraStatus=6;tick(2);draw(false,"ambiguous owner clears sample");
        cameraStatus=1;tick(2);draw(true,"single local camera");
        cameraStatus=5;tick(3);draw(false,"busy after world change");
        cameraStatus=1;tick(2);
    }
    SFMapPoseV1 pose{};pose.flags=SF_MAP_POSE_VALID|SF_MAP_POSE_HEADING;pose.position[0]=4000;pose.position[1]=512;pose.position[2]=3888;
    CHECK(store.PublishPlayer(2,pose,pose,GetTickCount64()));tick(2);
    auto prior=cameraReads;draw(true,"native pose");
    CHECK(prior==cameraReads && centerX==4000);

    auto count=draws;auto hash=shape;
    auto refresh=[&](const char* label){
        tick(2);draw(true,label);CHECK(shape!=hash || draws!=count);
        hash=shape;count=draws;
    };
    SFMapMarkerV1 mark{};mark.id=108;mark.flags=SF_MAP_MARKER_VISIBLE;mark.kind=0xA447CBA3u;
    mark.position[0]=4045;mark.position[1]=512;mark.position[2]=3888;
    CHECK(store.PublishMarkers(MapRuntime::Collection::World,2,{mark},GetTickCount64()));
    refresh("flame altar icon");
    mark.kind=10;mark.id=109;mark.position[0]=3958;
    CHECK(store.PublishMarkers(MapRuntime::Collection::Waypoints,2,{mark},GetTickCount64()));
    refresh("waypoint");
    SFMapEnvironmentV1 env{};env.minute_of_day=641;env.daytime=1;
    CHECK(store.PublishEnvironment(2,env,true,GetTickCount64()));refresh("clock");
    env.weather_kind=2;CHECK(store.PublishEnvironment(2,env,false,GetTickCount64()));refresh("weather");
    auto grid=std::make_shared<MapRuntime::FogSnapshot>();grid->world_width=grid->world_height=8192;
    grid->columns=grid->rows=32;grid->tiles.resize(32*32*1024,255);
    CHECK(!store.PublishFog(3,grid,GetTickCount64()));
    CHECK(store.PublishFog(2,grid,GetTickCount64()));
    refresh("fog");CHECK(fogs==1);
    auto complete=draws;
    tick(2,false,true);draw(false,"world screen");
    tick(2);draw(true,"reopened");CHECK(fogs==1&&draws==complete);
    CHECK(store.PublishPlayer(2,pose,pose,GetTickCount64()-16000));tick(2);
    draw(!before,"expired map pose");
    for(unsigned fail=2;fail<=8;++fail){cameraStatus=fail;tick(3+fail);draw(false,"reader unavailable");}
    cameraStatus=1;pinX=0;tick(20);draw(false,"bad position");
    pinX=4012;normW=0;tick(21);draw(false,"bad orientation");
    normW=1;tick(22,false,false,false);draw(false,"unfocused unknown HUD");
    tick(23);draw(!before,"new session");
    if(!before){
        cameraStatus=1;
        v["render_camera_fallback"]=false;values=v.dump();
        for(int i=0;i<36;++i)tick(23);
        draw(false,"camera setting disabled");
        v["render_camera_fallback"]=true;values=v.dump();
        for(int i=0;i<36;++i)tick(23);
        draw(true,"camera setting restored");
    }

    auto hp=std::make_shared<MapRuntime::HudProfile>(); hp->gameplay_screen=1; hp->maximum_age_ms=500;
    MapRuntime::hud_profile.store(hp);
    display=true;cameraStatus=1;pinX=4012;normW=1;
    auto control=[&](bool trusted,bool push, unsigned screen=1){
        auto now=GetTickCount64();
        MapRuntime::display_input=trusted?0:(now<<8)|screen;
        MapRuntime::observation=trusted?(now<<8)|screen:0;
        MapRuntime::UpdateCaptureSession(82,MapRuntime::HudGameplay(now),MapRuntime::HudKnown(now)&&!MapRuntime::HudGameplay(now),true);
        CHECK(bool(store.Acquire(0,now).frame.state_flags&SF_MAP_STATE_GAMEPLAY)==(trusted&&screen==1));
        toggle=push;CHECK(!m.p.update(ctx,&h,33333));toggle=false;
    };
    control(false,false); draw(true,"display-only local camera");
    control(false,true); CHECK(pressed==1);draw(true,"display-only ignores toggle");
    control(false,false,2);draw(false,"display menu");
    control(false,false);
    CHECK(store.PublishPlayer(store.Generation(),pose,pose,GetTickCount64()));
    control(false,true);CHECK(pressed==2);draw(true,"display-only native pose ignores toggle");
    control(true,false);control(true,true);CHECK(pressed==3);draw(false,"strict gameplay handles toggle");
    control(true,false);control(true,true);CHECK(pressed==4);draw(true,"strict gameplay handles toggle back");
    puts("PASS display-only input isolation and strict gameplay positive control with real Minimap toggle");
    display=false;
    tick(0,false);draw(false,"logout");
    m.end();CHECK(revoked&&drained);
    printf("PASS real Minimap DLL with ShroudForge map v1 and overlay v3 registry; fixture keybinds, no device. %zu assets, %u key reads, drained.\n",reads.size(),keys);
}
