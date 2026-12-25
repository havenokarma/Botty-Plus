// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "core.hpp"
#include "native-transaction.hpp"
#include <cerrno>
#include <fcntl.h>
#include <fstream>
#include <regex>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

namespace botty {
// The app package can carry the owner's private Switch runtime (prod.keys and
// firmware NCAs) under assets/switch. Copy it into the emulator data folder
// once, preserving anything already provisioned from Portal or by hand.
inline bool switchRuntimeReady(const fs::path& dataRoot) {
  std::error_code ec;
  const auto key=dataRoot/"keys/prod.keys";
  if(!fs::is_regular_file(key,ec)||fs::file_size(key,ec)==0)return false;
  const auto firmware=dataRoot/"firmware";
  if(!fs::is_directory(firmware,ec))return false;
  bool hasFirmware=false;
  for(const auto& entry:fs::directory_iterator(firmware,ec))if(entry.is_regular_file(ec)&&entry.path().extension()==".nca"){hasFirmware=true;break;}
  return hasFirmware&&fs::is_regular_file(dataRoot/"private-runtime.json",ec);
}
inline std::string switchReadBundled(const fs::path& path,size_t limit) {
  std::ifstream input(path,std::ios::binary);
  if(!input)throw std::runtime_error("Cannot read bundled Switch runtime");
  std::string data;char block[65536];
  while(input){
    input.read(block,sizeof block);const auto count=input.gcount();
    if(count>0)data.append(block,size_t(count));
    if(data.size()>limit)throw std::runtime_error("Bundled Switch runtime file exceeds size bound");
  }
  if(input.bad())throw std::runtime_error("Cannot read bundled Switch runtime");
  return data;
}
inline void switchWriteBundled(const fs::path& path,const std::string& data) {
  const auto temporary=path.string()+".tmp";
  const int fd=::open(temporary.c_str(),O_WRONLY|O_CREAT|O_TRUNC|O_NOFOLLOW,0644);
  if(fd<0)throw std::runtime_error("Cannot create Switch runtime file");
  size_t offset=0;bool ok=true;
  while(offset<data.size()){
    const auto count=::write(fd,data.data()+offset,data.size()-offset);
    if(count<0&&errno==EINTR)continue;
    if(count<=0){ok=false;break;}
    offset+=size_t(count);
  }
  if(ok&&::fsync(fd))ok=false;
  if(::close(fd))ok=false;
  if(!ok||::rename(temporary.c_str(),path.c_str())){
    ::unlink(temporary.c_str());
    throw std::runtime_error("Cannot save Switch runtime file");
  }
  ::chmod(path.c_str(),0644);
}
inline void provisionBundledSwitchRuntime(const fs::path& appRoot,const fs::path& dataRoot) {
  const auto source=appRoot/"assets/switch";
  if(!fs::is_regular_file(source/"keys/prod.keys")||!fs::is_regular_file(source/"private-runtime.json"))return;
  for(const auto& folder:{dataRoot/"keys",dataRoot/"firmware"}){
    std::error_code ec;
    if(!fs::is_directory(folder,ec))fs::create_directories(folder);
    ::chmod(folder.c_str(),0755);
  }
  if(switchRuntimeReady(dataRoot))return;
  const auto receiptText=switchReadBundled(source/"private-runtime.json",1024*1024);
  const auto receipt=json::parse(receiptText);
  const auto& inventory=receipt.at("inventory");
  if(!inventory.is_array()||inventory.size()<2||inventory.size()>2048)throw std::runtime_error("Invalid bundled Switch runtime inventory");
  for(const auto& item:inventory){
    const auto relative=item.at("path").get<std::string>();
    if(!std::regex_match(relative,std::regex(R"((keys/(prod\.keys|title\.keys)|firmware/[0-9a-fA-F]{32}\.nca))")))throw std::runtime_error("Unsafe bundled Switch runtime path");
    const auto size=item.at("size").get<uint64_t>();
    if(!size||size>128ULL*1024*1024)throw std::runtime_error("Invalid bundled Switch runtime size");
    const auto sourceFile=source/relative,destination=dataRoot/relative;
    std::error_code ec;
    if(fs::is_regular_file(destination,ec)&&fs::file_size(destination,ec)==size)continue;
    const auto data=switchReadBundled(sourceFile,size);
    if(data.size()!=size||nativeSha256(data)!=item.at("sha256").get<std::string>())throw std::runtime_error("Bundled Switch runtime verification failed");
    switchWriteBundled(destination,data);
  }
  switchWriteBundled(dataRoot/"private-runtime.json",receiptText);
}
}
