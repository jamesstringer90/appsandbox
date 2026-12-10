#include <metal_irconverter/metal_irconverter.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <memory>
#include <regex>
#include <stdexcept>
#include <string>
#include <vector>

extern void IRCompilerSetTargetTriple(IRCompiler *,const char *);

namespace {
using Bytes=std::vector<unsigned char>;
namespace fs=std::filesystem;

template<class T> T readAt(const Bytes &bytes,std::size_t offset)
{
    if(offset>bytes.size()||sizeof(T)>bytes.size()-offset)
        throw std::runtime_error("Invalid Apple triangle wrapper extent");
    T value{};
    std::memcpy(&value,bytes.data()+offset,sizeof(value));
    return value;
}

Bytes readBytes(const fs::path &path)
{
    std::ifstream input(path,std::ios::binary);
    if(!input)throw std::runtime_error("Cannot read "+path.string());
    Bytes result(std::istreambuf_iterator<char>(input),{});
    if(input.bad())throw std::runtime_error("Cannot read "+path.string());
    return result;
}

void writeBytes(const fs::path &path,const unsigned char *bytes,std::size_t size)
{
    std::ofstream output(path,std::ios::binary|std::ios::trunc);
    output.write(reinterpret_cast<const char *>(bytes),static_cast<std::streamsize>(size));
    output.close();
    if(!output)throw std::runtime_error("Cannot write "+path.string());
}

void extractAir(const Bytes &library,const fs::path &path)
{
    if(library.size()<96||std::memcmp(library.data(),"MTLB",4)||readAt<std::uint32_t>(library,88)!=1)
        throw std::runtime_error("Unsupported Apple triangle wrapper container");
    const auto offset=readAt<std::uint64_t>(library,72),count=readAt<std::uint64_t>(library,80);
    if(offset<96||count<20||offset>library.size()||count>library.size()-offset)
        throw std::runtime_error("Invalid Apple triangle wrapper extent");
    if(readAt<std::uint32_t>(library,offset)!=0x0b17c0deu||
       readAt<std::uint32_t>(library,offset+8)!=20)
        throw std::runtime_error("Invalid Apple triangle wrapper AIR");
    writeBytes(path,library.data()+offset,count);
}

void prepare(const std::string &version,const fs::path &work)
{
    const std::string triple="air64-apple-macosx"+version;
    for(std::uint32_t size=0;size<=32;++size){
        std::unique_ptr<IRCompiler,decltype(&IRCompilerDestroy)> compiler(IRCompilerCreate(),IRCompilerDestroy);
        std::unique_ptr<IRRayTracingPipelineConfiguration,decltype(&IRRayTracingPipelineConfigurationDestroy)>
            config(IRRayTracingPipelineConfigurationCreate(),IRRayTracingPipelineConfigurationDestroy);
        std::unique_ptr<IRMetalLibBinary,decltype(&IRMetalLibBinaryDestroy)>
            library(IRMetalLibBinaryCreate(),IRMetalLibBinaryDestroy);
        if(!compiler||!config||!library)throw std::runtime_error("Cannot allocate Apple ray-tracing wrapper state");
        IRCompilerSetTargetTriple(compiler.get(),triple.c_str());
        IRCompilerSetMinimumGPUFamily(compiler.get(),IRGPUFamilyApple10);
        IRCompilerSetHitgroupType(compiler.get(),IRHitGroupTypeTriangles);
        IRRayTracingPipelineConfigurationSetMaxAttributeSizeInBytes(config.get(),size);
        IRRayTracingPipelineConfigurationSetRayGenerationCompilationMode(config.get(),IRRayGenerationCompilationVisibleFunction);
        IRRayTracingPipelineConfigurationSetIntersectionFunctionCompilationMode(config.get(),IRIntersectionFunctionCompilationVisibleFunction);
        IRRayTracingPipelineConfigurationEnableDirectStateAccess(config.get(),false);
        IRCompilerSetRayTracingPipelineConfiguration(compiler.get(),config.get());
        if(!IRMetalLibSynthesizeIndirectIntersectionFunction(compiler.get(),library.get()))
            throw std::runtime_error("Cannot synthesize Apple triangle wrapper with "+std::to_string(size)+" attribute bytes");
        const void *data=nullptr;
        std::size_t count=0;
        const auto source=IRMetalLibGetBytecodeData(library.get());
        const auto mapping=source?dispatch_data_create_map(source,&data,&count):nullptr;
        if(!mapping||!data||!count){
            if(mapping)dispatch_release(mapping);
            throw std::runtime_error("Cannot map Apple ray-tracing wrapper");
        }
        const auto *bytes=static_cast<const unsigned char *>(data);
        Bytes original(bytes,bytes+count);
        dispatch_release(mapping);
        const auto base="original"+std::to_string(size);
        writeBytes(work/(base+".metallib"),original.data(),original.size());
        extractAir(original,work/(base+".air"));
    }
}

void replaceUnique(std::string &ir,const std::string &from,const std::string &to)
{
    const auto position=ir.find(from);
    if(position==std::string::npos||ir.find(from,position+from.size())!=std::string::npos)
        throw std::runtime_error("Unsupported Apple triangle wrapper instruction: "+from);
    ir.replace(position,from.size(),to);
}

void addFilter(const fs::path &path)
{
    const auto bytes=readBytes(path);
    std::string ir(bytes.begin(),bytes.end());
    const std::string wrapper="irconverter.wrapper.intersection.function.triangle";
    const std::string name="asbTriangleMayIntersect";
    const std::string declaration="declare zeroext i1 @"+name+"(i8 addrspace(1)*, <3 x float>, <3 x float>, <2 x float>)";
    const std::string entry="\ndefine { i1, i1 } @"+wrapper+"(";
    replaceUnique(ir,entry,"\n"+declaration+"\n"+entry);
    replaceUnique(ir,"float %mtl_ray_t_current) local_unnamed_addr {\nentry:\n",
        "float %mtl_ray_t_current, i8 addrspace(1)* %asb.primitive.data) local_unnamed_addr {\n"
        "asb.check:\n"
        "  %asb.keep = call zeroext i1 @"+name+"(i8 addrspace(1)* %asb.primitive.data, "
        "<3 x float> %mtl_object_ray_origin, <3 x float> %mtl_object_ray_direction, "
        "<2 x float> %air.barycentric_coord)\n"
        "  br i1 %asb.keep, label %entry, label %asb.reject\n\n"
        "asb.reject:\n  ret { i1, i1 } { i1 false, i1 true }\n\nentry:\n");
    std::smatch descriptor;
    const std::regex descriptorPattern(R"(i1, float\)\* @irconverter\.wrapper\.intersection\.function\.triangle, (!\d+), (!\d+),)");
    if(!std::regex_search(ir,descriptor,descriptorPattern))
        throw std::runtime_error("Unsupported Apple triangle wrapper descriptor");
    const std::string argumentId=descriptor[2].str(),original=descriptor[0].str();
    auto updated=original;
    replaceUnique(updated,"i1, float)*","i1, float, i8 addrspace(1)*)*");
    replaceUnique(ir,original,updated);
    const std::regex metadataPattern(R"(^!(\d+) =)",std::regex::ECMAScript|std::regex_constants::multiline);
    std::uint64_t greatest=0;
    bool hasMetadata=false;
    for(auto it=std::sregex_iterator(ir.begin(),ir.end(),metadataPattern);it!=std::sregex_iterator();++it){
        greatest=std::max(greatest,static_cast<std::uint64_t>(std::stoull((*it)[1].str())));
        hasMetadata=true;
    }
    const std::regex argPattern("^"+argumentId+R"( = !\{(?:!\d+, ){17}!\d+\})",
        std::regex::ECMAScript|std::regex_constants::multiline);
    std::smatch args;
    if(!hasMetadata||greatest==UINT64_MAX||!std::regex_search(ir,args,argPattern))
        throw std::runtime_error("Unsupported Apple triangle wrapper metadata");
    const auto newId=std::to_string(greatest+1);
    const auto arguments=args[0].str();
    replaceUnique(ir,arguments,arguments.substr(0,arguments.size()-1)+", !"+newId+"}");
    ir+="!"+newId+" = !{i32 18, !\"air.primitive_data\", !\"air.arg_type_name\", !\"uchar\", !\"air.arg_name\", !\"primitiveData\"}\n";
    writeBytes(path,reinterpret_cast<const unsigned char *>(ir.data()),ir.size());
}

void emitBytes(std::ostream &output,const Bytes &data)
{
    constexpr char hex[]="0123456789abcdef";
    for(std::size_t i=0;i<data.size();++i){
        const unsigned char value=data[i];
        output<<"0x"<<hex[value>>4]<<hex[value&15]<<',';
        if(i%32==31||i+1==data.size())output<<'\n';
    }
}

void emit(const fs::path &work,const fs::path &destination,unsigned count)
{
    const auto inlinePath=work/"inline.metallib";
    const auto inlineFilter=fs::exists(inlinePath)?readBytes(inlinePath):Bytes{};
    std::ofstream output(destination,std::ios::trunc);
    output<<"static const std::array<unsigned char,"<<inlineFilter.size()<<"> inlineRayQueryFilter={{\n";
    emitBytes(output,inlineFilter);
    output<<"}};\n";
    for(unsigned i=0;i<count;++i){
        for(const std::string name:{"original","linked"}){
            const auto base=name+std::to_string(i);
            output<<"static const unsigned char "<<base<<"[]={\n";
            emitBytes(output,readBytes(work/(base+".metallib")));
            output<<"};\n";
        }
    }
    output<<"static const std::array<RaytracingEdgeWrapper,"<<count<<"> edgeWrappers={{\n";
    for(unsigned i=0;i<count;++i){
        output<<"    {original"<<i<<",sizeof(original"<<i<<"),linked"<<i<<",sizeof(linked"<<i<<")},\n";
    }
    output<<"}};\n";
    output.close();
    if(!output)throw std::runtime_error("Cannot write "+destination.string());
}
}

int main(int argc,char **argv)
{
    try{
        if(argc==4&&std::string(argv[1])=="prepare")prepare(argv[2],argv[3]);
        else if(argc==3&&std::string(argv[1])=="filter")addFilter(argv[2]);
        else if(argc==4&&std::string(argv[1])=="emit")emit(argv[2],argv[3],33);
        else throw std::runtime_error("Invalid ray-tracing edge filter build arguments");
        return 0;
    }catch(const std::exception &error){
        std::cerr<<error.what()<<'\n';
        return 1;
    }
}
