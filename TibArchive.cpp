#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cwctype>
#include <string_view>
#include "tib.hpp"

namespace {
constexpr int endArchive=10, noMemory=11, badArchive=13, unknown=14;
constexpr int cannotOpen=15, cannotCreate=16, readError=18, writeError=19;
constexpr int aborted=21, unsupported=24;
constexpr int skip=0, test=1, extract=2;

struct OpenData {
    wchar_t* name;
    int mode, result;
    wchar_t* comment;
    int commentCapacity, commentSize, commentState;
};

struct Header {
    wchar_t archive[1024], path[1024];
    int flags;
    unsigned packed, packedHigh, unpacked, unpackedHigh;
    int os, crc, time, version, method, attributes;
    char* comment;
    int commentCapacity, commentSize, commentState;
    char reserved[1024];
};

using Progress = int (WINAPI*)(wchar_t*, int);

struct Item {
    std::wstring path;
    size_t volume;
    TSK_INUM_T inode;
    std::uint64_t size;
    bool folder;
};

struct Frame {
    std::wstring prefix;
    TSK_INUM_T inode;
    std::vector<tib::Entry> contents;
    size_t next=0;
};

std::wstring wide(const std::string& value) {
    if(value.empty())return {};
    const int n=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,value.data(),
                                    static_cast<int>(value.size()),nullptr,0);
    if(!n)return {};
    std::wstring out(n,L'\0');
    if(!MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,value.data(),
                            static_cast<int>(value.size()),out.data(),n))return {};
    return out;
}

bool safeName(const std::wstring& name) {
    if(name.empty() || name.back()==L'.' || name.back()==L' ' ||
       name.find_first_of(L"<>:\"/\\|?*")!=std::wstring::npos ||
       std::any_of(name.begin(),name.end(),[](wchar_t c){return c<32;}))return false;
    auto stem=name.substr(0,name.find(L'.'));
    while(!stem.empty() && stem.back()==L' ')stem.pop_back();
    std::transform(stem.begin(),stem.end(),stem.begin(),[](wchar_t c){return static_cast<wchar_t>(towupper(c));});
    return stem!=L"CON" && stem!=L"PRN" && stem!=L"AUX" && stem!=L"NUL" &&
           stem!=L"CONIN$" && stem!=L"CONOUT$" &&
           !(stem.size()==4 && (stem.starts_with(L"COM")||stem.starts_with(L"LPT")) &&
             std::wstring_view(L"0123456789¹²³").find(stem.back())!=std::wstring_view::npos);
}

struct Session {
    std::wstring filename;
    tib::Archive archive;
    std::vector<std::unique_ptr<tib::Volume>> volumes;
    std::vector<Frame> tree;
    size_t nextVolume=0;
    Item current{};
    bool hasCurrent=false, descend=false;
    Progress progress=nullptr;

    explicit Session(const wchar_t* path):filename(path),archive(tib::fs::path(path)) {
        for(auto& map:archive.maps()) {
            try {volumes.push_back(std::make_unique<tib::Volume>(archive,std::move(map)));}
            catch(const std::runtime_error&) {}
        }
    }

    bool advance() {
        if(descend) {
            descend=false;
            tree.push_back({current.path,current.inode,tib::list(*volumes[current.volume],current.inode)});
        }
        while(true) {
            if(tree.empty()) {
                if(nextVolume>=volumes.size())return false;
                const auto i=nextVolume++;
                current={L"Partition "+std::to_wstring(i+1),i,volumes[i]->fileSystem->root_inum,0,true};
                descend=true;
                return true;
            }
            auto& frame=tree.back();
            if(frame.next==frame.contents.size()){tree.pop_back();continue;}
            const auto& entry=frame.contents[frame.next++];
            const auto name=wide(entry.name);
            if(!safeName(name) || frame.prefix.size()+1+name.size()>=1024)continue;
            if(entry.folder && (tree.size()>=128 || std::any_of(tree.begin(),tree.end(),
                [&](const Frame& parent){return parent.inode==entry.inode;})))continue;
            current={frame.prefix+L"\\"+name,nextVolume-1,entry.inode,entry.size,entry.folder};
            descend=entry.folder;
            return true;
        }
    }
};

int transfer(Session& session, int op, const wchar_t* directory, const wchar_t* name) {
    if(op==skip)return 0;
    if(op!=extract && op!=test)return unsupported;
    if(!session.hasCurrent)return badArchive;
    const auto& item=session.current;
    tib::fs::path destination;
    if(op==extract) {
        if(!name || !*name)return cannotCreate;
        destination=tib::fs::path(name);
        if(destination.is_relative()) {
            if(!directory || !*directory)return cannotCreate;
            for(const auto& part:destination)if(part==L"..")return cannotCreate;
            destination=tib::fs::path(directory)/destination;
        }
        if(item.folder) {
            std::error_code ec;
            tib::fs::create_directories(destination,ec);
            return ec?cannotCreate:0;
        }
        std::error_code ec;
        tib::fs::create_directories(destination.parent_path(),ec);
        if(ec)return cannotCreate;
    } else if(item.folder)return 0;

    auto fs=session.volumes[item.volume]->fileSystem;
    std::unique_ptr<TSK_FS_FILE,decltype(&tsk_fs_file_close)> file(
        tsk_fs_file_open_meta(fs,nullptr,item.inode),tsk_fs_file_close);
    if(!file)return readError;
    std::vector<char> data(1024*1024);
    HANDLE output=INVALID_HANDLE_VALUE;
    if(op==extract) {
        output=CreateFileW(destination.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL,nullptr);
        if(output==INVALID_HANDLE_VALUE)return cannotCreate;
    }

    int code=0;
    try {
        for(std::uint64_t offset=0;offset<item.size;) {
            const auto n=static_cast<DWORD>(std::min<std::uint64_t>(data.size(),item.size-offset));
            if(tsk_fs_file_read(file.get(),offset,data.data(),n,TSK_FS_FILE_READ_FLAG_NONE)!=static_cast<ssize_t>(n)) {
                code=readError;break;
            }
            if(output!=INVALID_HANDLE_VALUE) {
                DWORD written=0;
                if(!WriteFile(output,data.data(),n,&written,nullptr)||written!=n){code=writeError;break;}
            }
            if(session.progress && !session.progress(session.current.path.data(),static_cast<int>(n))) {
                code=aborted;break;
            }
            offset+=n;
        }
    } catch(...) {code=readError;}
    if(output!=INVALID_HANDLE_VALUE) {
        if(!code && !FlushFileBuffers(output))code=writeError;
        if(!CloseHandle(output) && !code)code=writeError;
        if(code)DeleteFileW(destination.c_str());
    }
    return code;
}
}

#define API extern "C" __declspec(dllexport)
API HANDLE WINAPI OpenArchiveW(OpenData* data) noexcept {
    if(!data)return nullptr;
    data->result=cannotOpen;
    data->commentSize=0;
    data->commentState=0;
    if(!data->name || !*data->name)return nullptr;
    try {
        auto session=std::make_unique<Session>(data->name);
        if(session->volumes.empty()){data->result=unknown;return nullptr;}
        data->result=0;
        return session.release();
    } catch(const std::bad_alloc&) {data->result=noMemory;}
      catch(...) {data->result=badArchive;}
    return nullptr;
}

API int WINAPI ReadHeaderExW(HANDLE handle,Header* header) noexcept {
    if(!handle || !header)return badArchive;
    auto& session=*static_cast<Session*>(handle);
    try {
        session.hasCurrent=false;
        if(!session.advance())return endArchive;
        auto& item=session.current;
        std::fill_n(header->archive,1024,L'\0');
        std::fill_n(header->path,1024,L'\0');
        std::copy_n(session.filename.begin(),std::min<size_t>(session.filename.size(),1023),header->archive);
        std::copy(item.path.begin(),item.path.end(),header->path);
        header->flags=0;
        header->packed=header->unpacked=static_cast<unsigned>(item.size);
        header->packedHigh=header->unpackedHigh=static_cast<unsigned>(item.size>>32);
        header->os=header->crc=header->time=header->version=header->method=0;
        header->attributes=item.folder?FILE_ATTRIBUTE_DIRECTORY:FILE_ATTRIBUTE_ARCHIVE;
        header->commentSize=header->commentState=0;
        session.hasCurrent=true;
        return 0;
    } catch(const std::bad_alloc&) {return noMemory;}
      catch(...) {return badArchive;}
}

API int WINAPI ProcessFileW(HANDLE handle,int operation,wchar_t* destPath,wchar_t* destName) noexcept {
    if(!handle)return badArchive;
    try {return transfer(*static_cast<Session*>(handle),operation,destPath,destName);}
    catch(const std::bad_alloc&){return noMemory;}
    catch(...){return readError;}
}

API int WINAPI CloseArchive(HANDLE handle) noexcept {delete static_cast<Session*>(handle);return 0;}
API int WINAPI GetPackerCaps() noexcept {return 4;}
API void WINAPI SetProcessDataProcW(HANDLE handle,Progress progress) noexcept {
    if(handle && handle!=INVALID_HANDLE_VALUE)static_cast<Session*>(handle)->progress=progress;
}
API void WINAPI SetChangeVolProcW(HANDLE, int (WINAPI*)(wchar_t*,int)) noexcept {}

// WCX ANSI compatibility
namespace {
struct AnsiOpen {
    char* name;
    int mode, result;
    char* comment;
    int commentCapacity, commentSize, commentState;
};

struct AnsiHeader {
    char archive[260], path[260];
    int flags, packed, unpacked, os, crc, time, version, method, attributes;
    char* comment;
    int commentCapacity, commentSize, commentState;
};

std::wstring fromAnsi(const char* text) {
    if (!text) return {};
    const int count = MultiByteToWideChar(CP_ACP, 0, text, -1, nullptr, 0);
    if (!count) throw std::runtime_error("Invalid ANSI path");
    std::wstring result(count, L'\0');
    if (!MultiByteToWideChar(CP_ACP, 0, text, -1, result.data(), count))
        throw std::runtime_error("Invalid ANSI path");
    result.pop_back();
    return result;
}

bool toAnsi(const wchar_t* text, char* target, int capacity) {
    return WideCharToMultiByte(CP_ACP, 0, text, -1, target, capacity,
                               nullptr, nullptr) != 0;
}
}

API HANDLE WINAPI OpenArchive(AnsiOpen* data) noexcept {
    if (!data) return nullptr;
    data->result = cannotOpen;
    data->commentSize = data->commentState = 0;
    try {
        auto path = fromAnsi(data->name);
        OpenData wide{};
        wide.name = path.data();
        wide.mode = data->mode;
        auto handle = OpenArchiveW(&wide);
        data->result = wide.result;
        return handle;
    } catch (const std::bad_alloc&) {
        data->result = noMemory;
    } catch (...) {
        data->result = cannotOpen;
    }
    return nullptr;
}

API int WINAPI ReadHeader(HANDLE handle, AnsiHeader* out) noexcept {
    if (!out) return badArchive;
    Header wide{};
    const int status = ReadHeaderExW(handle, &wide);
    if (status) return status;
    out->archive[0] = '\0';
    toAnsi(wide.archive, out->archive, 260);
    if (!toAnsi(wide.path, out->path, 260)) return badArchive;
    out->flags = wide.flags;
    out->packed = wide.packedHigh ? -1 : static_cast<int>(wide.packed);
    out->unpacked = wide.unpackedHigh ? -1 : static_cast<int>(wide.unpacked);
    out->os = wide.os;
    out->crc = wide.crc;
    out->time = wide.time;
    out->version = wide.version;
    out->method = wide.method;
    out->attributes = wide.attributes;
    out->commentSize = out->commentState = 0;
    return 0;
}

API int WINAPI ProcessFile(HANDLE handle, int operation, char* destPath, char* destName) noexcept {
    try {
        auto path = fromAnsi(destPath);
        auto name = fromAnsi(destName);
        return ProcessFileW(handle, operation, destPath ? path.data() : nullptr,
                            destName ? name.data() : nullptr);
    } catch (const std::bad_alloc&) {
        return noMemory;
    } catch (...) {
        return readError;
    }
}

API void WINAPI SetProcessDataProc(HANDLE, int (WINAPI*)(char*, int)) noexcept {}
API void WINAPI SetChangeVolProc(HANDLE, int (WINAPI*)(char*, int)) noexcept {}
