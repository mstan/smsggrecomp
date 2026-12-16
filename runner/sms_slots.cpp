/* sms_slots.cpp - see sms_slots.h. */
#include "sms_slots.h"
#include "sms_state.h"
#include "recomp_persistence/slot_store.hpp"
#include <cstdio>
#include <memory>
#include <string>

namespace {
std::unique_ptr<recomp::persistence::SlotStore> g_store;
void say(char *msg, size_t cap, const std::string &text){ if(msg&&cap)std::snprintf(msg,cap,"%s",text.c_str()); }
}

extern "C" int sms_slots_init(const char *dir, const char *exe_sha, const char *rom_sha,
                              const char *plan_sha, int is_gg){
    g_store.reset();
    try {
        std::filesystem::create_directories(std::filesystem::u8path(dir));
        retro::state::StateIdentity id;
        id.abi_major=1;
        id.core_id="smsggrecomp";
        id.core_sha256=exe_sha?exe_sha:"";
        id.content_sha256=rom_sha?rom_sha:"";
        id.sim_options["platform"]=std::string(is_gg?"gg":"sms");
        id.sim_options["content_plan"]=std::string(plan_sha?plan_sha:"");
        recomp::persistence::Serializer s;
        s.size=[]()->std::uint64_t{ return glue_state_save_guest(nullptr,0); };
        s.capture=[](void *dst,std::size_t n,std::string &error){
            if(glue_state_save_guest(dst,n)!=n){error="machine state capture failed";return false;}
            return true; };
        s.restore=[](const void *src,std::size_t n,std::string &error){
            if(!glue_state_load_guest(src,n)){error="state does not fit this machine";return false;}
            return true; };
        recomp::persistence::Limits limits;limits.slot_count=SMS_SLOT_COUNT;limits.max_snapshot_bytes=4u*1024u*1024u;
        g_store=std::make_unique<recomp::persistence::SlotStore>(std::filesystem::u8path(dir),id,s,limits);
        return 1;
    } catch(const std::exception &e){
        std::fprintf(stderr,"[states] unavailable: %s\n",e.what());
        return 0;
    }
}
extern "C" int sms_slots_available(void){ return g_store!=nullptr; }
extern "C" int sms_slots_save(unsigned slot, uint64_t frame, char *msg, size_t cap){
    if(!g_store){say(msg,cap,"Save states unavailable");return 0;}
    std::string error;
    if(g_store->busy()){say(msg,cap,"Still writing the previous state");return 0;}
    recomp::persistence::Result done;
    if(g_store->poll(done)&&!done.ok)std::fprintf(stderr,"[states] slot %u write failed: %s\n",done.slot+1,done.detail.c_str());
    if(!g_store->submit(slot,frame,{},recomp::persistence::Compression::zlib,error)){
        say(msg,cap,"Save failed: "+error);std::fprintf(stderr,"[states] save slot %u refused: %s\n",slot+1,error.c_str());return 0;
    }
    say(msg,cap,"Saving state "+std::to_string(slot+1));
    return 1;
}
extern "C" int sms_slots_poll(char *msg, size_t cap){
    if(!g_store)return 0;
    recomp::persistence::Result done;
    if(!g_store->poll(done))return 0;
    if(done.ok){say(msg,cap,"State "+std::to_string(done.slot+1)+" saved");
        std::fprintf(stderr,"[states] slot %u saved (%llu bytes)\n",done.slot+1,(unsigned long long)done.bytes);}
    else {say(msg,cap,"Save failed: "+done.detail);std::fprintf(stderr,"[states] slot %u write failed: %s\n",done.slot+1,done.detail.c_str());}
    return 1;
}
extern "C" int sms_slots_load(unsigned slot, char *msg, size_t cap){
    if(!g_store){say(msg,cap,"Save states unavailable");return 0;}
    {   /* Collect a pending write first (the store refuses a load until then). */
        recomp::persistence::Result done;
        bool got=g_store->busy()?(done=g_store->wait(),true):g_store->poll(done);
        if(got&&!done.ok)std::fprintf(stderr,"[states] slot %u write failed: %s\n",done.slot+1,done.detail.c_str()); }
    std::string error;
    if(!g_store->load(slot,error)){
        say(msg,cap,"Load refused: "+error);std::fprintf(stderr,"[states] load slot %u refused: %s\n",slot+1,error.c_str());return 0;
    }
    say(msg,cap,"State "+std::to_string(slot+1)+" loaded");
    std::fprintf(stderr,"[states] slot %u loaded\n",slot+1);
    return 1;
}
extern "C" void sms_slots_shutdown(void){
    if(g_store&&g_store->busy())g_store->wait();
    g_store.reset();
}
