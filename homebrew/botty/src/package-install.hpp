#pragma once
#include "core.hpp"
#include "notification.hpp"
#include "httplib.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <vector>
namespace botty {
// Installs complete PKG/FPKG downloads through ShadowMountPlus's local package
// queue. Botty keeps ownership of admission, progress, and persisted state;
// ShadowMountPlus keeps ownership of AppInstUtil and native PS5 installation.
class PackageInstall {
  int port_;
  fs::path stateFile_;
  mutable std::mutex mutex_;
  json state_{{"status","idle"}};
  std::thread worker_;
  std::atomic<bool> stop_{false};
  std::atomic<bool> busy_{false};
  std::chrono::steady_clock::time_point started_{};

  static std::string normalized(const fs::path& path) {
    std::error_code ec;
    auto value=fs::weakly_canonical(path,ec);
    if(ec)value=fs::absolute(path,ec);
    return value.lexically_normal().string();
  }
  static std::string friendly(const std::string& code) {
    if(code=="pkg_base_missing")return "Install the base package before patches or DLC";
    if(code=="pkg_already_installed")return "The base package is already installed";
    if(code=="pkg_queued")return "A package is already in the ShadowMountPlus queue";
    if(code=="pkg_queue_full")return "ShadowMountPlus package queue is full (32 packages)";
    if(code=="storage_busy")return "ShadowMountPlus is busy with another installation or file operation";
    return code.empty()?"ShadowMountPlus rejected the package operation":code;
  }
  json api(const std::string& route,const json& body,int readTimeout=10) const {
    httplib::Client client("127.0.0.1",port_);
    client.set_connection_timeout(1);client.set_read_timeout(readTimeout);client.set_write_timeout(5);
    auto response=client.Post("/api/v1/"+route,body.dump(),"application/json");
    if(!response)throw std::runtime_error("ShadowMountPlus is unavailable; package files are kept");
    json out;
    try{out=json::parse(response->body);}catch(...){throw std::runtime_error("ShadowMountPlus returned an invalid response");}
    if((response->status!=200&&response->status!=202)||out.value("status",-1)!=0)
      throw std::runtime_error(friendly(out.value("error",std::string{})));
    return out;
  }
  void saveLocked() const {try{writeJson(stateFile_,state_);}catch(...){}}
  json plan(const std::vector<fs::path>& files) const {
    std::map<std::string,fs::path> wanted;
    std::set<std::string> directories;
    for(const auto& file:files){wanted[normalized(file)]=file;directories.insert(file.parent_path().string());}
    json result=json::array();std::set<std::string> seen;
    for(const auto& directory:directories){
      size_t offset=0;
      for(unsigned page=0;page<64;++page){
        const auto listing=api("packages",{{"path",directory},{"offset",offset}});
        for(const auto& item:listing.value("entries",json::array())){
          if(item.value("directory",false))continue;
          const auto path=item.value("path",std::string{});
          const auto key=normalized(path);
          if(!wanted.count(key))continue;
          if(!item.value("installable",false))throw std::runtime_error("ShadowMountPlus cannot install "+fs::path(path).filename().string()+": invalid or unsupported PKG");
          if(!seen.insert(key).second)continue;
          auto entry=item;entry["file"]=fs::path(path).filename().string();
          result.push_back(std::move(entry));
        }
        if(!listing.value("truncated",false))break;
        const auto limit=listing.value("limit",0);
        if(limit<=0)break;
        offset+=static_cast<size_t>(limit);
      }
    }
    if(result.size()!=wanted.size())for(const auto& item:wanted)if(!seen.count(item.first))
      throw std::runtime_error("ShadowMountPlus did not recognize "+item.second.filename().string());
    const auto rank=[](const std::string& kind){return kind=="base"?0:kind=="patch"?1:kind=="dlc"?2:3;};
    std::sort(result.begin(),result.end(),[&](const json& a,const json& b){
      const auto ka=rank(a.value("kind",std::string{})),kb=rank(b.value("kind",std::string{}));
      if(ka!=kb)return ka<kb;
      const auto va=a.value("version",std::string{}),vb=b.value("version",std::string{});
      if(va!=vb)return va<vb;
      return a.value("path",std::string{})<b.value("path",std::string{});
    });
    return result;
  }
  void run() noexcept {
    unsigned failures=0;
    while(!stop_.load()){
      try{
        uint64_t jobId=0;bool active=false;
        {std::lock_guard<std::mutex> guard(mutex_);active=busy_.load();jobId=state_.value("jobId",uint64_t(0));}
        if(!active||!jobId)return;
        const auto status=api("games/storage/status",{{"job_id",jobId}},5);
        failures=0;
        bool completed=false,failed=false;std::string notifyName;
        {
          std::lock_guard<std::mutex> guard(mutex_);
          notifyName=state_.value("name",std::string("Packages"));
          const auto packages=state_.value("packages",json::array());
          const double total=state_.value("total",0.0);
          const auto queueCompleted=std::min<size_t>(status.value("queue_completed",size_t(0)),packages.size());
          uint64_t completedBytes=0;
          for(size_t i=0;i<queueCompleted;++i)completedBytes+=packages[i].value("size_bytes",uint64_t(0));
          const auto currentTotal=status.value("total_bytes",uint64_t(0));
          const auto currentDone=std::min(currentTotal,status.value("processed_bytes",uint64_t(0)));
          const auto bytes=std::min<uint64_t>(static_cast<uint64_t>(total),completedBytes+currentDone);
          state_["bytes"]=bytes;
          state_["elapsed"]=std::chrono::duration<double>(std::chrono::steady_clock::now()-started_).count();
          const auto rate=status.value("speed_bytes_per_second",0.0);
          state_["rate"]=rate;
          state_["eta"]=rate>0&&total>static_cast<double>(bytes)?(total-static_cast<double>(bytes))/rate:-1.0;
          if(!packages.empty()){
            const auto index=std::min(queueCompleted,packages.size()-1);
            const auto& package=packages[index];
            state_["file"]=package.value("file",package.value("name",std::string{}));
            const auto kind=package.value("kind",std::string{});
            const char* label=kind=="base"?"base package":kind=="patch"?"update":kind=="dlc"?"DLC":"package";
            char phase[160];
            std::snprintf(phase,sizeof(phase),"Installing %s %zu of %zu",label,index+1,packages.size());
            state_["phase"]=phase;
          }
          const auto jobState=status.value("state","");
          const auto queueRunning=status.value("queue_running",false);
          if(jobState=="completed"&&!queueRunning&&status.value("result_status",0)==0){
            state_["status"]="completed";state_["bytes"]=total;state_["rate"]=0.0;state_["eta"]=-1.0;state_["error"]="";
            state_["phase"]="Packages installed. Original files are kept.";
            busy_.store(false);completed=true;
          }else if(jobState=="failed"||jobState=="cancelled"||(jobState=="completed"&&!queueRunning&&status.value("result_status",0)!=0)||(!status.value("active",false)&&!queueRunning&&jobState!="completed"&&jobState!="idle"&&jobState!="preparing")){
            const auto error=status.value("result_error",std::string{});
            state_["status"]=jobState=="cancelled"?"cancelled":"failed";
            state_["error"]=error.empty()?"Package installation stopped; check PS5 notifications before retrying":error;
            state_["phase"]="Package installation stopped";state_["rate"]=0.0;state_["eta"]=-1.0;
            busy_.store(false);failed=true;
          }
          saveLocked();
        }
        if(completed){try{notifySystem("Botty+: "+notifyName+" installed.");}catch(...){}return;}
        if(failed){try{notifySystem("Botty+: Package installation failed.");}catch(...){}return;}
      }catch(const std::exception& error){
        if(++failures>=5){
          std::lock_guard<std::mutex> guard(mutex_);
          state_["status"]="failed";state_["error"]=std::string("Lost ShadowMountPlus installation status: ")+error.what();
          state_["phase"]="Package installation status lost";state_["rate"]=0.0;state_["eta"]=-1.0;
          busy_.store(false);saveLocked();return;
        }
      }
      for(int wait=0;wait<10&&!stop_.load();++wait)std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  }
public:
  PackageInstall(int port,fs::path stateFile):port_(port),stateFile_(std::move(stateFile)){}
  ~PackageInstall(){stop();}
  void init(){
    std::lock_guard<std::mutex> guard(mutex_);
    if(fs::is_regular_file(stateFile_))try{
      state_=json::parse(readText(stateFile_,1024*1024));
      if(state_.value("status","")=="running"){
        state_["status"]="failed";state_["error"]="Package installation was interrupted when Botty stopped. Check PS5 notifications and retry.";
        state_["phase"]="Interrupted";state_["rate"]=0.0;state_["eta"]=-1.0;saveLocked();
      }
    }catch(...){state_={{"status","idle"}};}
    busy_.store(false);
  }
  bool busy() const noexcept{return busy_.load();}
  bool installed(const std::string& hash) const {
    std::lock_guard<std::mutex> guard(mutex_);
    return !hash.empty()&&state_.value("status","")=="completed"&&state_.value("hash","")==hash;
  }
  json state() const {std::lock_guard<std::mutex> guard(mutex_);return state_;}
  json processingTask() const {
    std::lock_guard<std::mutex> guard(mutex_);
    const auto status=state_.value("status","");
    return status=="running"||status=="failed"||status=="cancelled"?state_:json::object();
  }
  json start(int torrentId,const std::string& hash,const std::string& name,const std::vector<fs::path>& files){
    std::lock_guard<std::mutex> guard(mutex_);
    if(busy_.load()||state_.value("status","")=="running")throw std::runtime_error("Another package installation is already running");
    if(worker_.joinable())worker_.join();
    const auto queue=api("packages/queue",{{"action","status"}});
    const auto storageStatus=api("games/storage/status",json::object());
    if(queue.value("queue_running",false)||!queue.value("entries",json::array()).empty()||storageStatus.value("active",false))
      throw std::runtime_error("ShadowMountPlus is busy with another installation or file operation; wait until it finishes");
    const auto packages=plan(files);
    if(packages.empty())throw std::runtime_error("No installable PKG/FPKG packages were found in this download");
    json install=json::array();bool baseInstalled=false;unsigned bases=0;
    for(const auto& package:packages){
      if(package.value("kind","")=="base"&&package.value("installed",false)){baseInstalled=true;continue;}
      if(package.value("base_installed",false))baseInstalled=true;
      if(package.value("kind","")=="base")++bases;
      install.push_back(package);
    }
    if(bases>1)throw std::runtime_error("Multiple base packages found; install them manually from ShadowMountPlus");
    if(!bases&&!baseInstalled)throw std::runtime_error("This download has no base package; patches and DLC need the installed base game");
    if(install.empty())throw std::runtime_error("All packages in this download are already installed");
    uint64_t total=0;
    for(const auto& package:install){const auto bytes=package.value("size_bytes",uint64_t(0));if(bytes>UINT64_MAX-total)throw std::runtime_error("Package set is too large");total+=bytes;}
    bool startedCall=false;
    try{
      for(const auto& package:install)api("packages/queue",{{"action","add"},{"path",package.at("path").get<std::string>()}});
      const auto accepted=api("packages/queue",{{"action","start"}});
      startedCall=true;
      const auto jobId=accepted.value("job_id",uint64_t(0));
      if(!jobId)throw std::runtime_error("ShadowMountPlus did not return an installation job ID");
      started_=std::chrono::steady_clock::now();
      state_={{"id","package-"+std::to_string(torrentId)},{"kind","package"},{"status","running"},{"name",name},{"torrentId",torrentId},{"hash",hash},{"jobId",jobId},{"packages",install},{"total",total},{"bytes",0},{"unit","bytes"},{"rate",0.0},{"eta",-1.0},{"elapsed",0.0},{"file",""},{"phase","Starting package installation"},{"error",""}};
      busy_.store(true);saveLocked();
      worker_=std::thread([this]{run();});
      return state_;
    }catch(...){
      if(!startedCall)try{api("packages/queue",{{"action","clear"}});}catch(...){}
      throw;
    }
  }
  void stop(){stop_.store(true);if(worker_.joinable())worker_.join();}
};
}
