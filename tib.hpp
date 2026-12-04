#pragma once
#include <tsk/libtsk.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>
#include <zlib.h>

namespace tib {
using Byte = unsigned char;
using Bytes = std::vector<Byte>;
namespace fs = std::filesystem;
constexpr std::uint64_t blockSize = 262144;

inline std::uint64_t le(std::span<const Byte> data, size_t at, size_t count) {
    if (count > 8 || at > data.size() || count > data.size() - at)
        throw std::runtime_error("Truncated metadata");
    std::uint64_t value = 0;
    for (size_t i = 0; i < count; ++i) value |= std::uint64_t(data[at+i]) << (8*i);
    return value;
}

inline Bytes expand(std::span<const Byte> data, size_t limit, size_t* consumed = nullptr) {
    z_stream stream{};
    if (inflateInit(&stream) != Z_OK) throw std::runtime_error("Unable to initialize zlib");
    struct End { z_stream& stream; ~End() { inflateEnd(&stream); } } end{stream};
    stream.next_in = const_cast<Byte*>(data.data());
    stream.avail_in = static_cast<uInt>(data.size());
    Bytes output;
    std::array<Byte, 32768> buffer{};
    int result;
    do {
        stream.next_out = buffer.data();
        stream.avail_out = static_cast<uInt>(buffer.size());
        result = inflate(&stream, Z_NO_FLUSH);
        const auto count = buffer.size() - stream.avail_out;
        if (count > limit - output.size() || (result != Z_OK && result != Z_STREAM_END))
            throw std::runtime_error("Invalid compressed block");
        output.insert(output.end(), buffer.begin(), buffer.begin() + count);
    } while (result != Z_STREAM_END);
    if (consumed) *consumed = stream.total_in;
    return output;
}

struct Row { std::uint64_t offset; std::uint32_t length; };
using Map = std::vector<Row>;

class Archive {
    std::ifstream input;
    std::uint64_t size;
    std::uint64_t metadataStart = 0;
public:
    explicit Archive(const fs::path& path) : input(path, std::ios::binary), size(fs::file_size(path)) {
        if (!input || size < 128) throw std::runtime_error("Unable to open TIB");
    }

    Bytes read(std::uint64_t offset, size_t length) {
        if (offset > size || length > size - offset) throw std::runtime_error("Read outside TIB");
        input.clear();
        input.seekg(static_cast<std::streamoff>(offset));
        Bytes data(length);
        if (!input.read(reinterpret_cast<char*>(data.data()), length)) throw std::runtime_error("TIB read failed");
        return data;
    }

    std::vector<Map> maps() {
        auto header = read(0, 32);
        auto footer = read(size - 48, 48);
        if (le(header,0,8) != 0x20a2b924ceULL || le(header,20,4) != 1
            || !std::equal(header.rbegin(),header.rend(),footer.begin()+16))
            throw std::runtime_error("Unsupported TIB header");
        auto expected = le(header,24,4);
        std::fill(header.begin()+24,header.begin()+28,0);
        if (adler32(1,header.data(),32) != expected) throw std::runtime_error("TIB header checksum mismatch");
        auto length = le(footer,8,8);
        if (length < 8 || length > size - 80) throw std::runtime_error("Invalid TIB footer");
        const auto end = length + 32;
        auto locator = read(end-8,8);
        length = le(locator,0,4);
        if (le(locator,4,4) != 0x94e18a2b || length < 8 || length > 4096 || length > end-40)
            throw std::runtime_error("Unsupported TIB trailer");
        const auto start = end-8-length;
        auto trailer = read(start,static_cast<size_t>(length));
        auto relative = le(trailer,3,trailer[2]);
        if (relative >= start-32 || start-32-relative > 65536)
            throw std::runtime_error("Invalid TIB metadata pointer");
        metadataStart = relative+32;
        auto blob = read(metadataStart,static_cast<size_t>(start-metadataStart));
        std::vector<Map> results;
        std::vector<std::uint64_t> seen;
        for (size_t p=0; p<blob.size(); ++p) {
            unsigned width=blob[p];
            size_t q=p+1+width;
            if (width<3 || width>8 || q+3>blob.size() || blob[q]!=1 || blob[q+1]!=0) continue;
            unsigned sw=blob[q+2];
            if (sw<1 || sw>5 || q+3+sw>blob.size()) continue;
            auto off=le(blob,p+1,width);
            auto count=le(blob,q+3,sw);
            if (off>=metadataStart-32 || count<8 || count>8*1024*1024 || count>metadataStart-32-off) continue;
            off+=32;
            if (std::find(seen.begin(),seen.end(),off)!=seen.end()) continue;
            try {
                auto field=read(off,static_cast<size_t>(count));
                auto skip=static_cast<size_t>(field[0])+1;
                if(skip>=field.size()) continue;
                auto raw=expand(std::span<const Byte>(field).subspan(skip),48*1024*1024);
                if (raw.empty() || raw.size()%12) continue;
                count=raw.size()/12;
                Map map;
                map.reserve(static_cast<size_t>(count));
                std::uint64_t running=0;
                for (size_t i=0;i<count;++i) {
                    std::uint64_t delta=0, len=0;
                    for (int j=0;j<8;++j) delta|=std::uint64_t(raw[j*count+i])<<(j*8);
                    for (int j=0;j<4;++j) len|=std::uint64_t(raw[(j+8)*count+i])<<(j*8);
                    auto location=(delta&1) ? running-(delta>>1) : running+(delta>>1);
                    running=location+len;
                    if(len && (location>=metadataStart-32 || len>blockSize+4096 || len>metadataStart-32-location))
                        throw std::runtime_error("Invalid TIB block pointer");
                    map.push_back({len ? location+32 : 0, static_cast<std::uint32_t>(len)});
                }
                seen.push_back(off);
                results.push_back(std::move(map));
            } catch (const std::runtime_error&) {}
        }
        return results;
    }

    Bytes block(Row row) {
        if (!row.length) return Bytes(blockSize);
        const auto size = static_cast<size_t>(std::min<std::uint64_t>(row.length+8, metadataStart-row.offset));
        auto packed=read(row.offset,size);
        auto mask=le(packed,0,8);
        size_t used=0;
        auto raw=expand(std::span<const Byte>(packed).subspan(8),blockSize,&used);
        if (used+8!=row.length && used!=row.length) throw std::runtime_error("Length mismatch");
        Bytes result(blockSize);
        size_t cursor=0;
        for(size_t i=0;i<64;++i) if((mask>>i)&1) {
            if (raw.size()-cursor<4096) throw std::runtime_error("Invalid cluster bitmap");
            std::copy_n(raw.begin()+cursor,4096,result.begin()+i*4096);
            cursor+=4096;
        }
        if(cursor!=raw.size()) throw std::runtime_error("Invalid block length");
        return result;
    }
};

struct Image {
    struct Hook { TSK_IMG_INFO base{}; Image* owner{}; } hook;
    Archive& archive;
    Map rows;
    std::uint64_t length=0;
    TSK_IMG_INFO* handle=nullptr;
    struct Slot { size_t index=static_cast<size_t>(-1); Bytes data; };
    std::array<Slot,64> cache{};
    Image(Archive& a,Map m):archive(a),rows(std::move(m)) {hook.owner=this;}
    ~Image() {if(handle) tsk_img_close(handle);}
    void read(std::uint64_t offset,char* out,size_t count) {
        while(count) {
            size_t index=static_cast<size_t>(offset/blockSize);
            size_t within=static_cast<size_t>(offset%blockSize);
            size_t take=std::min(count,static_cast<size_t>(blockSize)-within);
            if(index>=rows.size() || !rows[index].length) std::memset(out,0,take);
            else {
                auto& slot=cache[index%cache.size()];
                if(slot.index!=index) {slot.data=archive.block(rows[index]);slot.index=index;}
                std::memcpy(out,slot.data.data()+within,take);
            }
            out+=take; offset+=take; count-=take;
        }
    }
    static ssize_t callback(TSK_IMG_INFO* base,TSK_OFF_T off,char* out,size_t count) noexcept {
        auto& self=*reinterpret_cast<Hook*>(base)->owner;
        if(off<0 || static_cast<std::uint64_t>(off)>self.length) return -1;
        count=static_cast<size_t>(std::min<std::uint64_t>(count,self.length-off));
        try {self.read(off,out,count);return static_cast<ssize_t>(count);}
        catch (...) {return -1;}
    }
    static void close(TSK_IMG_INFO*) {}
    static void show(TSK_IMG_INFO*,FILE*) {}
};

struct Volume {
    std::unique_ptr<Image> image;
    TSK_FS_INFO* fileSystem=nullptr;
    explicit Volume(Archive& archive,Map rows):image(std::make_unique<Image>(archive,std::move(rows))) {
        std::array<Byte,512> boot{};
        image->read(0,reinterpret_cast<char*>(boot.data()),boot.size());
        auto sectors=le(boot,40,8), spc=le(boot,13,1);
        if(std::memcmp(boot.data()+3,"NTFS    ",8) || le(boot,11,2)!=512 ||
           le(boot,510,2)!=0xaa55 || !spc || !sectors || sectors>UINT64_MAX/512)
            throw std::runtime_error("Unsupported NTFS volume");
        image->length=sectors*512;
        auto cluster=spc*512;
        for(auto pos:{48,56}) {
            auto lcn=le(boot,pos,8);
            if(lcn>=image->length/cluster) throw std::runtime_error("NTFS MFT outside volume");
            char marker[4]{};
            image->read(lcn*cluster,marker,4);
            if(std::memcmp(marker,"FILE",4)) throw std::runtime_error("MFT check failed");
        }
        image->handle=tsk_img_open_external(&image->hook,image->length,512,Image::callback,Image::close,Image::show);
        if(!image->handle) throw std::runtime_error("Cannot initialize NTFS reader");
        fileSystem=tsk_fs_open_img(image->handle,0,TSK_FS_TYPE_NTFS);
        if(!fileSystem) throw std::runtime_error("Cannot open NTFS");
        try {
            auto clusters=sectors/spc;
            auto mapped=image->rows.size()*blockSize/cluster;
            if(mapped<clusters) {
                std::unique_ptr<TSK_FS_FILE,decltype(&tsk_fs_file_close)> bitmap(
                    tsk_fs_file_open_meta(fileSystem,nullptr,6),tsk_fs_file_close);
                if(!bitmap) throw std::runtime_error("Missing NTFS allocation bitmap");
                std::array<char,4096> chunk{};
                for(auto at=mapped/8;at<(clusters+7)/8;) {
                    auto n=static_cast<size_t>(std::min<std::uint64_t>(chunk.size(),(clusters+7)/8-at));
                    if(tsk_fs_file_read(bitmap.get(),at,chunk.data(),n,TSK_FS_FILE_READ_FLAG_NONE)!=static_cast<ssize_t>(n))
                        throw std::runtime_error("Cannot verify omitted clusters");
                    for(size_t i=0;i<n;++i) {
                        auto b=static_cast<unsigned char>(chunk[i]);
                        auto first=(at+i)*8;
                        for(unsigned bit=0;bit<8;++bit)
                            if(first+bit>=mapped && first+bit<clusters && (b&(1u<<bit)))
                                throw std::runtime_error("TIB omits allocated clusters");
                    }
                    at+=n;
                }
            }
        } catch (...) {tsk_fs_close(fileSystem);fileSystem=nullptr;throw;}
    }
    ~Volume(){if(fileSystem) tsk_fs_close(fileSystem);}
};

struct Entry {std::string name; TSK_INUM_T inode; bool folder; std::uint64_t size;};
inline std::vector<Entry> list(Volume& volume,TSK_INUM_T inode) {
    std::unique_ptr<TSK_FS_DIR,decltype(&tsk_fs_dir_close)> dir(tsk_fs_dir_open_meta(volume.fileSystem,inode),tsk_fs_dir_close);
    if(!dir) throw std::runtime_error("Cannot open directory");
    std::vector<Entry> entries;
    for(size_t i=0;i<tsk_fs_dir_getsize(dir.get());++i) {
        std::unique_ptr<TSK_FS_FILE,decltype(&tsk_fs_file_close)> item(tsk_fs_dir_get(dir.get(),i),tsk_fs_file_close);
        if(!item || !item->name || !item->meta || !(item->name->flags&TSK_FS_NAME_FLAG_ALLOC) ||
           !(item->meta->flags&TSK_FS_META_FLAG_ALLOC)) continue;
        auto type=item->meta->type;
        std::string name=item->name->name ? item->name->name : "";
        if(name.empty() || name=="." || name==".." || item->meta->addr<16 ||
           (type!=TSK_FS_META_TYPE_DIR && type!=TSK_FS_META_TYPE_REG)) continue;
        entries.push_back({name,item->meta->addr,type==TSK_FS_META_TYPE_DIR,static_cast<std::uint64_t>(item->meta->size)});
    }
    std::sort(entries.begin(),entries.end(),[](const auto& a,const auto& b){
        return a.folder!=b.folder ? a.folder : a.name<b.name;
    });
    return entries;
}
}
