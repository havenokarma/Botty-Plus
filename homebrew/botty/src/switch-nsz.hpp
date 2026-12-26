// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "switch-metadata.hpp"
#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <regex>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include <zstd.h>

namespace botty {
namespace switch_nsz {
constexpr uint64_t kHeaderSize=0x4000;

inline void readAt(int fd,uint64_t at,unsigned char* destination,size_t size){
  size_t done=0;
  while(done<size){
    const auto got=::pread(fd,destination+done,size-done,off_t(at+done));
    if(got<0&&errno==EINTR)continue;
    if(got<=0)throw std::runtime_error("Truncated NSZ file");
    done+=size_t(got);
  }
}
inline uint64_t le(const unsigned char* p,unsigned n){return switchLE(p,n);}

struct Section {uint64_t offset=0,size=0,cryptoType=1;std::array<unsigned char,16> key{},counter{};};
struct NczHeader {
  std::array<unsigned char,kHeaderSize> raw{};
  uint64_t ncaSize=0;
  std::vector<Section> ranges;
  bool block=false;
  uint8_t exponent=0;
  uint32_t blockCount=0;
  uint64_t decompressedSize=0;
  uint64_t dataStart=0;
  std::vector<uint32_t> blockSizes;
};
inline NczHeader readNczHeader(int fd,uint64_t base,uint64_t memberSize){
  if(memberSize<kHeaderSize+16)throw std::runtime_error("Truncated NSZ compressed NCA");
  NczHeader out;
  readAt(fd,base,out.raw.data(),kHeaderSize);
  unsigned char prefix[16];
  readAt(fd,base+kHeaderSize,prefix,sizeof prefix);
  if(std::memcmp(prefix,"NCZSECTN",8))throw std::runtime_error("Invalid NCZ section table");
  const auto count=le(prefix+8,8);
  if(!count||count>262144||count> (memberSize-kHeaderSize-16)/64)throw std::runtime_error("Invalid NCZ section count");
  std::vector<unsigned char> table(size_t(count*64));
  readAt(fd,base+kHeaderSize+16,table.data(),table.size());
  std::vector<Section> sections;
  for(uint64_t i=0;i<count;++i){
    const auto* p=table.data()+i*64;
    Section s;
    s.offset=le(p,8);s.size=le(p+8,8);s.cryptoType=le(p+16,8);
    std::copy_n(p+32,16,s.key.begin());std::copy_n(p+48,16,s.counter.begin());
    if(s.offset>std::numeric_limits<uint64_t>::max()-s.size)throw std::runtime_error("Invalid NCZ section range");
    if(s.cryptoType!=1&&s.cryptoType!=3&&s.cryptoType!=4)throw std::runtime_error("Unsupported NCZ crypto type");
    sections.push_back(s);
  }
  std::sort(sections.begin(),sections.end(),[](const Section& a,const Section& b){return a.offset<b.offset;});
  uint64_t end=0;
  for(size_t i=0;i<sections.size();++i){
    const auto& s=sections[i];
    if(i&&s.offset<end)throw std::runtime_error("Overlapping NCZ sections");
    end=s.offset+s.size;
  }
  out.ncaSize=std::max<uint64_t>(kHeaderSize,end);
  if(out.ncaSize<kHeaderSize)throw std::runtime_error("Invalid NCZ NCA size");
  uint64_t cursor=kHeaderSize;
  auto gap=[&](uint64_t until,uint64_t from){if(until>from){Section g;g.offset=from;g.size=until-from;g.cryptoType=1;out.ranges.push_back(g);}};
  for(const auto& s:sections){
    const auto start=std::max<uint64_t>(s.offset,kHeaderSize),stop=s.offset+s.size;
    if(stop<=kHeaderSize)continue;
    gap(start,cursor);
    Section r=s;r.offset=start;r.size=stop-start;
    out.ranges.push_back(r);
    cursor=stop;
  }
  gap(out.ncaSize,cursor);
  out.decompressedSize=out.ncaSize-kHeaderSize;
  uint64_t pos=kHeaderSize+16+count*64;
  unsigned char block[32];
  readAt(fd,base+pos,block,8);
  if(std::memcmp(block,"NCZBLOCK",8)==0){
    out.block=true;
    readAt(fd,base+pos+8,block,16);
    const auto version=block[0],type=block[1],exponent=block[3];
    const auto blocks=le(block+4,4);
    const auto decompressed=le(block+8,8);
    if(version!=2||type!=1||exponent<14||exponent>32||!blocks||blocks>16777216)throw std::runtime_error("Invalid NCZBLOCK header");
    out.exponent=exponent;out.blockCount=uint32_t(blocks);out.decompressedSize=decompressed;
    if(decompressed!=out.ncaSize-kHeaderSize)throw std::runtime_error("NCZBLOCK decompressed size mismatch");
    if(uint64_t(blocks)*4>64ULL*1024*1024)throw std::runtime_error("NCZ block table exceeds bounds");
    std::vector<unsigned char> sizes(size_t(uint64_t(blocks)*4));
    readAt(fd,base+pos+24,sizes.data(),sizes.size());
    out.blockSizes.resize(size_t(blocks));
    uint64_t total=0;
    for(uint64_t i=0;i<blocks;++i){const auto n=le(sizes.data()+i*4,4);if(!n||n>uint64_t(1)<<exponent||n>std::numeric_limits<uint32_t>::max())throw std::runtime_error("Invalid NCZ block size");out.blockSizes[size_t(i)]=uint32_t(n);total+=n;}
    out.dataStart=pos+24+sizes.size();
    if(out.dataStart>memberSize||total>memberSize-out.dataStart)throw std::runtime_error("NCZ blocks exceed member size");
  }else{
    out.block=false;out.dataStart=pos;
  }
  return out;
}
inline uint64_t nczOutputSize(int fd,uint64_t base,uint64_t memberSize){return readNczHeader(fd,base,memberSize).ncaSize;}

inline std::vector<unsigned char> encryptCtr(const Section& section,uint64_t offset,const unsigned char* data,size_t size){
  const auto block=offset>>4;const auto skip=unsigned(offset&15);
  std::array<unsigned char,16> iv{};
  std::copy_n(section.counter.begin(),8,iv.begin());
  for(unsigned i=0;i<8;++i)iv[8+i]=static_cast<unsigned char>((block>>(56-8*i))&0xff);
  std::vector<unsigned char> input(size_t(skip)+size);
  std::copy_n(data,size,input.begin()+skip);
  auto encrypted=switchDecrypt(EVP_aes_128_ctr(),section.key.data(),iv.data(),input);
  return {encrypted.begin()+skip,encrypted.begin()+skip+size};
}

class OutputFile {
  int fd_=-1;
public:
  uint64_t position=0;
  explicit OutputFile(const fs::path& path){
    fd_=::open(path.c_str(),O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW,0644);
    if(fd_<0)throw std::runtime_error("Cannot create decompressed Switch file");
  }
  ~OutputFile(){if(fd_>=0)::close(fd_);}
  OutputFile(const OutputFile&)=delete;OutputFile& operator=(const OutputFile&)=delete;
  void write(const unsigned char* data,size_t size){
    size_t done=0;
    while(done<size){
      const auto got=::write(fd_,data+done,size-done);
      if(got<0&&errno==EINTR)continue;
      if(got<=0)throw std::runtime_error("Cannot write decompressed Switch file");
      done+=size_t(got);
    }
    position+=size;
  }
  void close(){
    if(fd_<0)throw std::runtime_error("Decompressed Switch file is already closed");
    if(::fsync(fd_))throw std::runtime_error("Cannot flush decompressed Switch file");
    if(::close(fd_)){fd_=-1;throw std::runtime_error("Cannot close decompressed Switch file");}
    fd_=-1;
  }
};

struct Distributor {
  const std::vector<Section>& ranges;
  OutputFile& file;
  const std::function<void()>& check;
  const Reporter& report;
  std::string filename;
  EVP_MD_CTX* digest=nullptr;
  uint64_t total=0,lastReported=0;
  size_t index=0;
  uint64_t position=kHeaderSize;
  Distributor(const NczHeader& header,OutputFile& output,const std::function<void()>& verify,const Reporter& progress,const std::string& name,EVP_MD_CTX* hash)
      :ranges(header.ranges),file(output),check(verify),report(progress),filename(name),digest(hash),total(header.ncaSize){}
  void consume(const unsigned char* data,size_t size){
    size_t at=0;
    while(at<size){
      if(check)check();
      while(index<ranges.size()&&position>=ranges[index].offset+ranges[index].size)++index;
      if(index>=ranges.size())throw std::runtime_error("NCZ stream exceeds NCA sections");
      const auto& section=ranges[index];
      if(position<section.offset)throw std::runtime_error("NCZ stream gap is not covered by a section");
      const auto take=size_t(std::min<uint64_t>(size-at,section.offset+section.size-position));
      if(section.cryptoType==3||section.cryptoType==4){
        const auto encrypted=encryptCtr(section,position,data+at,take);
        file.write(encrypted.data(),encrypted.size());
        if(digest&&EVP_DigestUpdate(digest,encrypted.data(),encrypted.size())!=1)throw std::runtime_error("Cannot hash decompressed NCA");
      }else{
        file.write(data+at,take);
        if(digest&&EVP_DigestUpdate(digest,data+at,take)!=1)throw std::runtime_error("Cannot hash decompressed NCA");
      }
      at+=take;position+=take;
      if(report&&(position-lastReported>=4ULL*1024*1024||position==total)){report({"Decompressing Switch release",filename,position,total});lastReported=position;}
    }
  }
};

inline void decompressNcz(int fd,uint64_t base,uint64_t memberSize,OutputFile& output,const std::string& filename,const std::function<void()>& check,const Reporter& report){
  const auto header=readNczHeader(fd,base,memberSize);
  output.write(header.raw.data(),header.raw.size());
  struct Digest{ EVP_MD_CTX* p; ~Digest(){if(p)EVP_MD_CTX_free(p);} } hash{EVP_MD_CTX_new()};
  if(!hash.p||EVP_DigestInit_ex(hash.p,EVP_sha256(),nullptr)!=1||EVP_DigestUpdate(hash.p,header.raw.data(),header.raw.size())!=1)throw std::runtime_error("Cannot initialize decompressed NCA digest");
  Distributor distribute(header,output,check,report,filename,hash.p);
  if(header.block){
    const uint64_t blockSize=uint64_t(1)<<header.exponent;
    uint64_t dataAt=header.dataStart;
    for(uint32_t i=0;i<header.blockCount;++i){
      if(check)check();
      const auto compressed=header.blockSizes[i];
      uint64_t expected=blockSize;
      if(i+1==header.blockCount){const auto remainder=header.decompressedSize%blockSize;if(remainder)expected=remainder;}
      if(compressed>memberSize-dataAt)throw std::runtime_error("Truncated NCZ block");
      std::vector<unsigned char> input(compressed);
      readAt(fd,base+dataAt,input.data(),input.size());
      dataAt+=compressed;
      if(compressed<expected){
        std::vector<unsigned char> plain(static_cast<size_t>(expected));
        const auto got=ZSTD_decompress(plain.data(),plain.size(),input.data(),input.size());
        if(ZSTD_isError(got)||got!=expected)throw std::runtime_error("Cannot decompress NCZ block");
        distribute.consume(plain.data(),plain.size());
      }else if(compressed==expected)distribute.consume(input.data(),input.size());
      else throw std::runtime_error("Invalid NCZ block layout");
    }
  }else{
    struct Context{ZSTD_DStream* ptr;~Context(){if(ptr)ZSTD_freeDStream(ptr);}} context{ZSTD_createDStream()};
    if(!context.ptr||ZSTD_isError(ZSTD_initDStream(context.ptr)))throw std::runtime_error("Cannot initialize zstd stream");
    std::vector<unsigned char> input(1<<20),outputBuffer(1<<20);
    uint64_t dataAt=header.dataStart;
    while(dataAt<memberSize){
      if(check)check();
      const auto want=size_t(std::min<uint64_t>(input.size(),memberSize-dataAt));
      readAt(fd,base+dataAt,input.data(),want);dataAt+=want;
      ZSTD_inBuffer in{input.data(),want,0};
      while(in.pos<in.size){
        ZSTD_outBuffer out{outputBuffer.data(),outputBuffer.size(),0};
        const auto result=ZSTD_decompressStream(context.ptr,&out,&in);
        if(ZSTD_isError(result))throw std::runtime_error("Cannot decompress NSZ stream");
        if(out.pos)distribute.consume(outputBuffer.data(),out.pos);
      }
    }
  }
  if(distribute.position!=header.ncaSize)throw std::runtime_error("Decompressed NSZ size does not match its sections");
  if(report)report({"Decompressing Switch release",filename,header.ncaSize,header.ncaSize});
  std::array<unsigned char,32> digest{};unsigned digestLength=0;
  if(EVP_DigestFinal_ex(hash.p,digest.data(),&digestLength)!=1||digestLength!=32)throw std::runtime_error("Cannot finalize decompressed NCA digest");
  std::string stem=asciiLower(fs::path(filename).stem().string());
  if(std::regex_match(stem,std::regex("[0-9a-f]{32}"))&&switchHex(digest.data(),16)!=stem)throw std::runtime_error("Decompressed NCA SHA-256 mismatch");
}

struct PfsEntry {std::string name;uint64_t start=0,size=0;};
inline std::vector<PfsEntry> readPfs0(int fd,uint64_t fileSize,uint64_t& headerSize){
  if(fileSize<16)throw std::runtime_error("Truncated NSZ container");
  unsigned char head[16];readAt(fd,0,head,16);
  if(std::memcmp(head,"PFS0",4))throw std::runtime_error("NSZ container is not PFS0");
  const auto count=le(head+4,4),strings=le(head+8,4);
  if(!count||count>16384||strings>4*1024*1024||count*24+16+strings>fileSize)throw std::runtime_error("Invalid NSZ partition table");
  const uint64_t dataAt=16+count*24+strings;
  std::vector<unsigned char> table(static_cast<size_t>(count*24));std::vector<unsigned char> names(static_cast<size_t>(strings));
  readAt(fd,16,table.data(),table.size());readAt(fd,16+count*24,names.data(),names.size());
  std::vector<PfsEntry> entries;std::vector<std::pair<uint64_t,uint64_t>> ranges;
  uint64_t firstData=std::numeric_limits<uint64_t>::max();
  for(uint64_t i=0;i<count;++i){
    const auto* e=table.data()+i*24;
    const auto offset=le(e,8),size=le(e+8,8),nameAt=le(e+16,4);
    if(nameAt>=strings||!size||offset>fileSize-dataAt||size>fileSize-dataAt-offset)throw std::runtime_error("Invalid NSZ member extent");
    const auto* name=reinterpret_cast<const char*>(names.data()+nameAt);
    const auto* end=static_cast<const char*>(std::memchr(name,0,size_t(strings-nameAt)));
    if(!end||end==name||end-name>1024)throw std::runtime_error("Invalid NSZ member name");
    std::string key(name,end);
    if(key.find_first_of("/\\")!=std::string::npos||key=="."||key=="..")throw std::runtime_error("Unsafe NSZ member name");
    entries.push_back({key,dataAt+offset,size});
    ranges.push_back({offset,offset+size});
    firstData=std::min(firstData,dataAt+offset);
  }
  std::sort(ranges.begin(),ranges.end());
  for(size_t i=1;i<ranges.size();++i)if(ranges[i].first<ranges[i-1].second)throw std::runtime_error("Overlapping NSZ members");
  headerSize=firstData;
  if(headerSize<dataAt)throw std::runtime_error("Invalid NSZ header padding");
  return entries;
}

inline void decompressNszToNsp(const fs::path& source,const fs::path& target,const Reporter& report,const std::function<void()>& check){
  const int fd=::open(source.c_str(),O_RDONLY|O_NOFOLLOW|O_NONBLOCK);
  if(fd<0)throw std::runtime_error("Cannot open NSZ file");
  struct Close{int fd;~Close(){if(fd>=0)::close(fd);}} guard{fd};
  struct stat st{};
  if(::fstat(fd,&st)||!S_ISREG(st.st_mode))throw std::runtime_error("NSZ source is not a regular file");
  uint64_t inputHeader=0;
  auto input=readPfs0(fd,uint64_t(st.st_size),inputHeader);
  struct OutEntry{std::string name;uint64_t sourceStart,sourceSize,targetSize;bool ncz;};
  std::vector<OutEntry> entries;entries.reserve(input.size());
  std::set<std::string> names;
  std::string strings;std::vector<uint32_t> nameOffsets;
  uint64_t outputSize=inputHeader;
  for(const auto& e:input){
    const auto ext=asciiLower(fs::path(e.name).extension().string());
    const bool ncz=ext==".ncz";
    std::string name=ncz?e.name.substr(0,e.name.size()-4)+".nca":e.name;
    if(!names.insert(name).second)throw std::runtime_error("Duplicate NSZ member after decompression");
    const auto size=ncz?nczOutputSize(fd,e.start,e.size):e.size;
    entries.push_back({name,e.start,e.size,size,ncz});
    nameOffsets.push_back(uint32_t(strings.size()));strings+=name;strings.push_back('\0');
    outputSize+=size;
  }
  const uint64_t rawHeader=16+uint64_t(entries.size())*24+strings.size();
  const uint64_t headerSize=std::max<uint64_t>(inputHeader,rawHeader);
  if(headerSize-16-uint64_t(entries.size())*24>uint32_t(std::numeric_limits<uint32_t>::max()))throw std::runtime_error("NSZ output header exceeds bounds");
  std::vector<unsigned char> header(size_t(headerSize),0);
  std::memcpy(header.data(),"PFS0",4);
  auto put=[&](size_t at,uint64_t value,unsigned bytes){for(unsigned i=0;i<bytes;++i)header[at+i]=static_cast<unsigned char>((value>>(8*i))&0xff);};
  put(4,entries.size(),4);put(8,headerSize-16-uint64_t(entries.size())*24,4);
  uint64_t offset=0;
  for(size_t i=0;i<entries.size();++i){
    const auto at=16+i*24;
    put(at,offset,8);put(at+8,entries[i].targetSize,8);put(at+16,nameOffsets[i],4);
    offset+=entries[i].targetSize;
  }
  std::copy(strings.begin(),strings.end(),header.begin()+16+int64_t(entries.size())*24);
  OutputFile output(target);
  output.write(header.data(),header.size());
  for(const auto& e:entries){
    if(check)check();
    if(e.ncz)decompressNcz(fd,e.sourceStart,e.sourceSize,output,e.name,check,report);
    else{
      uint64_t at=0;
      while(at<e.sourceSize){
        const auto want=size_t(std::min<uint64_t>(4*1024*1024,e.sourceSize-at));
        std::vector<unsigned char> data(want);
        readAt(fd,e.sourceStart+at,data.data(),want);
        output.write(data.data(),data.size());at+=want;
      }
    }
  }
  if(output.position!=outputSize)throw std::runtime_error("NSZ output size mismatch");
  output.close();
  (void)outputSize;
}
}
inline void decompressNszToNsp(const fs::path& source,const fs::path& target,const Reporter& report,const std::function<void()>& check){switch_nsz::decompressNszToNsp(source,target,report,check);}
}
