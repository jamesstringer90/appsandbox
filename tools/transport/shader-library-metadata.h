#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace asb {

struct ShaderLibraryFunction {
    std::string name,unmangled;
    std::uint32_t kind=0;
    std::vector<std::string> dependencies;
};

struct ShaderLibraryMetadata {
    std::vector<ShaderLibraryFunction> functions;
    std::set<std::string,std::less<>> subobjects;
};

inline bool externalLibraryDependencies(const ShaderLibraryMetadata &metadata)
{
    return std::any_of(metadata.functions.begin(),metadata.functions.end(),[](const auto &function){
        return !function.dependencies.empty();});
}

inline bool readShaderLibraryMetadata(const void *data,std::size_t size,ShaderLibraryMetadata &output)
{
    struct View {
        const std::byte *data=nullptr;
        std::size_t size=0;
        bool read(std::size_t offset,std::uint32_t &value) const
        {
            if(offset>size||size-offset<4)return false;
            std::memcpy(&value,data+offset,4);return true;
        }
        bool part(std::size_t offset,std::uint32_t &kind,View &value) const
        {
            if(offset>size||size-offset<8)return false;
            std::uint32_t bytes=0;
            if(!read(offset,kind)||!read(offset+4,bytes)||bytes>size-offset-8)return false;
            value={data+offset+8,bytes};return true;
        }
    };
    if(!data||size<32)return false;
    const View container{static_cast<const std::byte *>(data),size};
    std::uint32_t magic=0,bytes=0,count=0;
    if(!container.read(0,magic)||magic!=0x43425844||!container.read(24,bytes)||bytes!=size||
        !container.read(28,count)||count>(size-32)/4)return false;
    View rdat;
    for(std::uint32_t i=0;i<count;++i){
        std::uint32_t offset=0,kind=0;View part;
        if(!container.read(32+4ull*i,offset)||!container.part(offset,kind,part))return false;
        if(kind==0x54414452){if(rdat.size)return false;rdat=part;}
    }
    std::uint32_t version=0,parts=0;
    if(!rdat.read(0,version)||version<0x10||!rdat.read(4,parts)||parts>(rdat.size-8)/4)return false;
    View strings,indices,table,subobjects;
    for(std::uint32_t i=0;i<parts;++i){
        std::uint32_t offset=0,kind=0;View part;
        if(!rdat.read(8+4ull*i,offset)||!rdat.part(offset,kind,part))return false;
        auto *target=kind==1?&strings:kind==2?&indices:kind==4?&table:kind==6?&subobjects:nullptr;
        if(target){if(target->size)return false;*target=part;}
    }
    const auto string=[&](std::uint32_t offset,std::string &value){
        if(offset>=strings.size)return false;
        const auto *start=reinterpret_cast<const char *>(strings.data+offset);
        const auto *end=static_cast<const char *>(std::memchr(start,0,strings.size-offset));
        if(!end)return false;value.assign(start,end);return true;
    };
    ShaderLibraryMetadata result;
    std::uint32_t records=0,stride=0;
    if(!table.read(0,records)||!table.read(4,stride)||stride<44||
        records>(table.size-8)/stride||!strings.size||indices.size%4)return false;
    result.functions.reserve(records);
    for(std::uint32_t i=0;i<records;++i){
        const auto offset=8+std::size_t(i)*stride;
        std::uint32_t name=0,unmangled=0,dependencyOffset=0;
        ShaderLibraryFunction entry;
        if(!table.read(offset,name)||!table.read(offset+4,unmangled)||!table.read(offset+12,dependencyOffset)||
            !table.read(offset+16,entry.kind)||!string(name,entry.name)||!string(unmangled,entry.unmangled)||entry.name.empty())return false;
        if(dependencyOffset!=UINT32_MAX){
            std::uint32_t dependencies=0;const auto words=indices.size/4;
            if(dependencyOffset>=words||!indices.read(4ull*dependencyOffset,dependencies)||dependencies>words-dependencyOffset-1)return false;
            entry.dependencies.reserve(dependencies);
            for(std::uint32_t j=0;j<dependencies;++j){
                std::uint32_t dependency=0;std::string value;
                if(!indices.read(4ull*(std::uint64_t(dependencyOffset)+1+j),dependency)||
                    !string(dependency,value)||value.empty())return false;
                entry.dependencies.push_back(std::move(value));
            }
        }
        result.functions.push_back(std::move(entry));
    }
    if(subobjects.size){
        if(!subobjects.read(0,records)||!subobjects.read(4,stride)||stride<8||
            records>(subobjects.size-8)/stride)return false;
        for(std::uint32_t i=0;i<records;++i){
            std::uint32_t offset=0;std::string name;
            if(!subobjects.read(8+std::size_t(i)*stride+4,offset)||!string(offset,name)||name.empty()||
                !result.subobjects.insert(std::move(name)).second)return false;
        }
    }
    output=std::move(result);return true;
}

}
