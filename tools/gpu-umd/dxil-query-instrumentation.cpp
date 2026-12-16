#include "dxil-query-instrumentation.h"
#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <tuple>
#include <vector>

namespace asb::ddi {
namespace {
using Fields=std::vector<std::string>;
std::string_view trim(std::string_view s)
{
    while(!s.empty()&&(s.front()==' '||s.front()=='\t'||s.front()=='\r'))s.remove_prefix(1);
    while(!s.empty()&&(s.back()==' '||s.back()=='\t'||s.back()=='\r'))s.remove_suffix(1);
    return s;
}
bool begins(std::string_view v,std::string_view prefix)
{return v.size()>=prefix.size()&&v.substr(0,prefix.size())==prefix;}
bool number(std::string_view s,std::uint32_t &result)
{
    s=trim(s);const auto parsed=std::from_chars(s.data(),s.data()+s.size(),result);
    return parsed.ec==std::errc()&&parsed.ptr==s.data()+s.size();
}
bool value64(std::string_view s,std::uint64_t &result)
{
    s=trim(s);if(!begins(s,"i64 "))return false;s=trim(s.substr(4));
    if(!s.empty()&&s.front()=='-'){
        std::int64_t signedValue=0;const auto parsed=std::from_chars(s.data(),s.data()+s.size(),signedValue);
        if(parsed.ec!=std::errc()||parsed.ptr!=s.data()+s.size())return false;
        result=static_cast<std::uint64_t>(signedValue);return true;
    }
    const auto parsed=std::from_chars(s.data(),s.data()+s.size(),result);
    return parsed.ec==std::errc()&&parsed.ptr==s.data()+s.size();
}
bool value32(std::string_view s,std::uint32_t &result)
{
    s=trim(s);if(!begins(s,"i32 "))return false;s=trim(s.substr(4));
    if(!s.empty()&&s.front()=='-'){
        std::int32_t signedValue=0;const auto parsed=std::from_chars(s.data(),s.data()+s.size(),signedValue);
        if(parsed.ec!=std::errc()||parsed.ptr!=s.data()+s.size())return false;
        result=static_cast<std::uint32_t>(signedValue);return true;
    }
    return number(s,result);
}
bool value8(std::string_view s,std::uint32_t &result)
{
    s=trim(s);return begins(s,"i8 ")&&number(s.substr(3),result)&&result<=255;
}
bool tuple(std::string_view text,Fields &fields)
{
    text=trim(text);
    if(!begins(text,"!{")||text.size()<3||text.back()!='}')return false;
    text.remove_prefix(2);text.remove_suffix(1);fields.clear();
    if(trim(text).empty())return true;
    std::size_t start=0;std::vector<char> nesting;bool quoted=false,escape=false;
    for(std::size_t i=0;i<text.size();++i){
        const auto c=text[i];
        if(quoted){if(escape)escape=false;else if(c=='\\')escape=true;else if(c=='"')quoted=false;continue;}
        if(c=='"'){quoted=true;continue;}
        if(c=='('||c=='['||c=='{'||c=='<'){nesting.push_back(c);continue;}
        if(c==')'||c==']'||c=='}'||c=='>'){
            if(nesting.empty())return false;const auto open=nesting.back();nesting.pop_back();
            if((c==')'&&open!='(')||(c==']'&&open!='[')||(c=='}'&&open!='{')||(c=='>'&&open!='<'))return false;
            continue;
        }
        if(c==','&&nesting.empty()){fields.emplace_back(trim(text.substr(start,i-start)));start=i+1;}
    }
    if(quoted||!nesting.empty())return false;
    fields.emplace_back(trim(text.substr(start)));return true;
}
std::string renderTuple(const Fields &fields)
{
    std::string s="!{";
    for(const auto &field:fields){if(s.size()>2)s+=", ";s+=field;}
    return s+"}";
}
class ModuleText {
public:
    std::vector<std::string> lines;
    std::map<std::string,std::size_t,std::less<>> metadata;
    std::uint32_t next=0;
    explicit ModuleText(std::string_view source)
    {
        while(!source.empty()){
            const auto e=source.find('\n');auto line=source.substr(0,e);
            if(!line.empty()&&line.back()=='\r')line.remove_suffix(1);
            lines.emplace_back(line);
            if(begins(line,"!")){
                const auto split=line.find(" = ");
                if(split!=std::string_view::npos){
                    const auto key=line.substr(0,split);metadata.emplace(std::string(key),lines.size()-1);
                    std::uint32_t id=0;
                    if(number(key.substr(1),id)&&id<UINT32_MAX)next=std::max(next,id+1);
                }
            }
            if(e==std::string_view::npos)break;source.remove_prefix(e+1);
        }
    }
    bool get(std::string_view key,Fields &fields) const
    {
        const auto it=metadata.find(key);if(it==metadata.end())return false;
        const auto &line=lines[it->second];const auto split=line.find(" = ");
        return split!=std::string::npos&&tuple(std::string_view(line).substr(split+3),fields);
    }
    bool has(std::string_view key) const{return metadata.find(key)!=metadata.end();}
    void set(std::string key,const Fields &fields)
    {
        const auto line=key+" = "+renderTuple(fields);
        auto it=metadata.find(key);
        if(it!=metadata.end())lines[it->second]=line;
        else{metadata.emplace(std::move(key),lines.size());lines.push_back(line);}
    }
    std::string add(const Fields &fields)
    {
        const auto key="!"+std::to_string(next++);
        set(key,fields);return key;
    }
};

bool shaderNativeLowPrecision(const ModuleText &doc,const Fields &entry,bool &native)
{
    native=false;if(entry[4]=="null")return true;
    Fields properties;if(!doc.get(entry[4],properties)||properties.size()%2)return false;
    for(std::size_t i=0;i<properties.size();i+=2){
        std::uint32_t tag=0;if(!value32(properties[i],tag))return false;
        if(!tag){
            std::uint64_t flags=0;if(!value64(properties[i+1],flags))return false;
            native=(flags&(UINT64_C(1)<<23))!=0;
        }
    }
    return true;
}

class ProjectedInputPacking {
    struct Row {std::uint32_t mask=0,width=0,mode=0,firstSystem=4;bool compatible=true;};
    std::array<Row,32> rows_{};
    bool native16_;
    std::uint32_t dataWidth(std::uint32_t type) const noexcept
    {
        if(type==2||type==3||type==8||type==11||type==12)return native16_?16u:32u;
        if(type==1||type==4||type==5||type==9||type==13||type==14)return 32;
        return 0;
    }
public:
    explicit ProjectedInputPacking(bool native16):native16_(native16){}
    bool reserve(std::uint32_t reg,std::uint32_t col,std::uint32_t rows,std::uint32_t cols,
        std::uint32_t type,std::uint32_t mode,bool system)
    {
        if(!rows||!cols||reg>=rows_.size()||rows>rows_.size()-reg||col>=4||cols>4-col)return false;
        const auto mask=((1u<<cols)-1)<<col,width=dataWidth(type);
        for(unsigned row=reg;row<reg+rows;++row){
            auto &slot=rows_[row];if(slot.mask&mask)return false;
            if(!slot.mask){slot.width=width;slot.mode=mode;slot.compatible=width!=0;}
            else slot.compatible&=slot.width==width&&slot.mode==mode;
            slot.mask|=mask;if(system)slot.firstSystem=std::min(slot.firstSystem,col);
        }
        return true;
    }
    bool allocate(std::uint32_t rows,std::uint32_t cols,std::uint32_t type,std::uint32_t mode,
        std::uint32_t &reg,std::uint32_t &col)
    {
        const auto width=dataWidth(type);
        if(!rows||rows>rows_.size()||!cols||cols>4||!width)return false;
        for(unsigned first=0;first+rows<=rows_.size();++first){
            for(unsigned column=0;column+cols<=4;++column){
                const auto mask=((1u<<cols)-1)<<column;bool fits=true;
                for(unsigned row=first;row<first+rows;++row){
                    const auto &slot=rows_[row];
                    if(slot.mask&&(!slot.compatible||slot.width!=width||slot.mode!=mode||
                        (slot.mask&mask)||column+cols>slot.firstSystem||(rows>1&&slot.firstSystem<4))){
                        fits=false;break;
                    }
                }
                if(!fits)continue;
                reg=first;col=column;return reserve(reg,col,rows,cols,type,mode,false);
            }
        }
        return false;
    }
};

bool repackProjectedInputSignature(ModuleText &doc,const Fields &inputs,bool native16)
{
    struct Element {
        std::string ref;Fields row;
        std::uint32_t id=0,type=0,kind=0,mode=0,rows=0,cols=0,reg=0,col=0;
    };
    std::vector<Element> system,generic;
    std::set<std::uint32_t> systemRows;
    for(const auto &ref:inputs){
        Element e;e.ref=ref;
        if(!doc.get(ref,e.row)||e.row.size()!=11||!value32(e.row[8],e.reg))return false;
        if(e.reg==UINT32_MAX)continue;
        if(!value32(e.row[0],e.id)||!value8(e.row[2],e.type)||!value8(e.row[3],e.kind)||
            !value8(e.row[5],e.mode)||!value32(e.row[6],e.rows)||!value8(e.row[7],e.cols)||
            !value8(e.row[9],e.col)||!e.rows||e.rows>32||!e.cols||e.col>=4||e.cols>4-e.col||
            e.reg>UINT32_MAX-e.rows)return false;
        if(e.kind){
            for(unsigned row=e.reg;row<e.reg+e.rows;++row)systemRows.insert(row);
            system.push_back(std::move(e));
        }else generic.push_back(std::move(e));
    }
    if(systemRows.size()>32)return false;
    std::map<std::uint32_t,std::uint32_t> mappedRows;
    std::uint32_t nextRow=0;for(auto row:systemRows)mappedRows.emplace(row,nextRow++);
    ProjectedInputPacking packing(native16);
    for(auto &e:system){
        const auto reg=mappedRows.at(e.reg);
        if(!packing.reserve(reg,e.col,e.rows,e.cols,e.type,e.mode,true))return false;
        e.row[8]="i32 "+std::to_string(reg);
        doc.set(e.ref,e.row);
    }
    std::sort(generic.begin(),generic.end(),[](const auto &a,const auto &b){
        return std::make_tuple(a.cols!=4,a.mode,32u-a.rows,4u-a.cols,a.id)<
            std::make_tuple(b.cols!=4,b.mode,32u-b.rows,4u-b.cols,b.id);
    });
    for(auto &e:generic){
        std::uint32_t reg=0,col=0;
        if(!packing.allocate(e.rows,e.cols,e.type,e.mode,reg,col))return false;
        e.row[8]="i32 "+std::to_string(reg);e.row[9]="i8 "+std::to_string(col);
        doc.set(e.ref,e.row);
    }
    return true;
}

// Exact DXIL tool-UAV resource metadata and operation signatures are from
// Microsoft DirectXShaderCompiler PixPassHelpers::CreateGlobalUAVResource
// and CreateHandleForResource. Native SDK assembler owns the resulting
// DXIL metadata/container; this pass only adds application-independent
// query counters to an alternate shader, never changes the original.
constexpr std::uint32_t toolSpace=UINT32_MAX-1;
struct StageInfo {const char *name;std::uint32_t counter;};
constexpr std::array<StageInfo,8> stageInfo{{
    {"vs",2},{"ps",7},{"cs",10},{"gs",3},{"hs",8},{"ds",9},{"ms",12},{"as",11}
}};

struct VertexCapture {
    std::uint32_t vertexId=UINT32_MAX,instanceId=UINT32_MAX,positionId=UINT32_MAX;
    std::map<std::size_t,std::string> stores;
};

struct GeometryStreamCapture {
    std::uint32_t verticesPerPrimitive=0,streamMask=0,maxVertices=0,rasterMask=0,instances=0,clipCount=0;
    bool payload=false;
    std::map<std::size_t,std::string> operations;
    std::map<std::size_t,std::uint32_t> emissions;
    std::string rasterAllocations,rasterHeader;
};

bool geometryStreamState(const ModuleText &doc,const Fields &entry,GeometryStreamCapture &capture)
{
    Fields properties,state;
    if(entry[4]=="null"||!doc.get(entry[4],properties)||properties.size()%2)return false;
    bool found=false;
    for(std::size_t i=0;i<properties.size();i+=2){
        std::uint32_t tag=0;if(!value32(properties[i],tag))return false;
        if(tag==1){
            if(found||!doc.get(properties[i+1],state)||state.size()!=5)return false;
            found=true;
        }
    }
    std::uint32_t topology=0;
    if(!found||!value32(state[2],capture.streamMask)||!capture.streamMask||capture.streamMask>15||
        !value32(state[3],topology))return false;
    if(!value32(state[1],capture.maxVertices)||!value32(state[4],capture.instances))return false;
    switch(topology){
    case 1:capture.verticesPerPrimitive=1;break;
    case 3:capture.verticesPerPrimitive=2;break;
    case 5:capture.verticesPerPrimitive=3;break;
    default:return false;
    }
    return true;
}

// DXIL GS state and stream instructions use Microsoft's actual metadata
// layout (DxilMetadataHelper::kDxilGSStateTag / fields and opcodes 97-99).
// Count complete primitives as they are emitted, including those that
// cannot fit in the bound native stream-output storage.
bool captureGeometryStreams(const ModuleText &doc,const Fields &entry,
    std::size_t insertion,std::size_t declaration,GeometryStreamCapture &capture)
{
    if(!geometryStreamState(doc,entry,capture))return false;
    bool inEntry=true;
    for(std::size_t i=insertion;i<declaration;++i){
        const auto line=trim(doc.lines[i]);
        if(line=="}"){inEntry=false;continue;}
        const auto dxop=line.find("@dx.op.");
        if(dxop==std::string_view::npos||line.find("call void ")==std::string_view::npos)continue;
        const auto name=line.substr(dxop);
        const bool emit=begins(name,"@dx.op.emitStream(");
        const bool cut=begins(name,"@dx.op.cutStream(");
        const bool both=begins(name,"@dx.op.emitThenCutStream(");
        if(!emit&&!cut&&!both)continue;
        if(!inEntry)return false;
        const auto start=name.find('('),end=name.find(')',start);
        Fields args;
        std::uint32_t opcode=0,stream=0;
        if(end==std::string_view::npos||!tuple("!{"+std::string(name.substr(start+1,end-start-1))+"}",args)||
            args.size()!=2||!value32(args[0],opcode)||opcode!=(emit?97u:cut?98u:99u)||
            !value8(args[1],stream)||stream>3||!(capture.streamMask&(1u<<stream)))return false;
        const auto suffix=std::to_string(i);
        const auto strip="%asb.query.so.strip."+std::to_string(stream);
        std::string operation;
        if(emit||both){
            capture.emissions.emplace(i,stream);
            const auto base="%asb.query.so."+suffix;
            const auto offset=QueryStreamOutputOffset+stream*8;
            operation+="  "+base+".old = load i32, i32* "+strip+", align 4\n";
            operation+="  "+base+".next = add i32 "+base+".old, 1\n";
            operation+="  "+base+".complete = icmp uge i32 "+base+".next, "+
                std::to_string(capture.verticesPerPrimitive)+"\n";
            operation+="  "+base+".increment = zext i1 "+base+".complete to i32\n";
            operation+="  "+base+".low = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle %asb.query.handle, i32 0, i32 "+
                std::to_string(offset)+", i32 undef, i32 undef, i32 "+base+".increment)\n";
            operation+="  "+base+".sum = add i32 "+base+".low, "+base+".increment\n";
            operation+="  "+base+".overflow = icmp ult i32 "+base+".sum, "+base+".low\n";
            operation+="  "+base+".carry = zext i1 "+base+".overflow to i32\n";
            operation+="  "+base+".high = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle %asb.query.handle, i32 0, i32 "+
                std::to_string(offset+4)+", i32 undef, i32 undef, i32 "+base+".carry)\n";
            if(!both)operation+="  store i32 "+base+".next, i32* "+strip+", align 4\n";
        }
        if(cut||both)operation+="  store i32 0, i32* "+strip+", align 4\n";
        capture.operations.emplace(i,std::move(operation));
    }
    return true;
}

bool appendStreamLink(ModuleText &doc,Fields &entry,bool output,std::uint32_t &id,bool location=false)
{
    const std::string semantic=location?"!\"ASB_TESS_LOCATION\"":"!\"ASB_STREAM_OUTPUT_INSTANCE\"";
    Fields signatures,rows;
    if(!doc.get(entry[2],signatures)||signatures.size()!=3)return false;
    auto &signature=signatures[output?1:0];
    if(signature!="null"&&!doc.get(signature,rows))return false;
    std::uint32_t nextId=0,nextRow=0;
    for(const auto &ref:rows){
        Fields row;std::uint32_t element=0,start=0,count=0;
        if(!doc.get(ref,row)||row.size()!=11||row[1]==semantic||
            !value32(row[0],element)||element==UINT32_MAX||!value32(row[6],count)||!value32(row[8],start))return false;
        nextId=std::max(nextId,element+1);
        if(start<32){
            if(count>32-start)return false;
            nextRow=std::max(nextRow,start+count);
        }
    }
    if(nextRow>=32||nextId==UINT32_MAX)return false;
    id=nextId;
    rows.push_back(doc.add({"i32 "+std::to_string(id),semantic,location?"i8 9":"i8 5","i8 0",
        doc.add({"i32 0"}),"i8 0","i32 1",location?"i8 2":"i8 1","i32 "+std::to_string(nextRow),"i8 0","null"}));
    signature=doc.add(rows);
    doc.set(entry[2],signatures);
    return true;
}

bool captureStreamPayload(ModuleText &doc,const Fields &entry,
    std::size_t insertion,std::size_t declaration,const StreamOutputWire &wire,GeometryStreamCapture &capture,
    std::uint32_t drawInstanceInput,bool domain)
{
    StreamOutputCaptureLayout layout{};
    const bool rasterized=wire.rasterizedStream!=UINT32_MAX;
    if(domain){
        if(rasterized||drawInstanceInput!=UINT32_MAX)return false;
        capture.instances=capture.maxVertices=capture.verticesPerPrimitive=capture.streamMask=1;
    }
    if(!capture.instances||!capture.maxVertices||
        (capture.verticesPerPrimitive!=1&&(capture.streamMask&(capture.streamMask-1)))||
        !streamOutputCaptureLayout(wire,layout))return false;
    Fields signatures,outputs;
    if(entry[2]=="null"||!doc.get(entry[2],signatures)||signatures.size()!=3||
        signatures[1]=="null"||!doc.get(signatures[1],outputs))return false;
    struct Component {std::uint32_t id,row,column,stream,slot,offset;};
    struct Element {std::uint32_t id,stream,start,rows,column,columns;};
    std::vector<Element> elements;
    for(const auto &ref:outputs){
        Fields row;Element e{};
        if(!doc.get(ref,row)||row.size()!=11||!value32(row[0],e.id)||!value32(row[6],e.rows)||
            !value8(row[7],e.columns)||!value32(row[8],e.start)||!value8(row[9],e.column)||
            !e.rows||!e.columns||e.columns>4||e.column>4-e.columns)return false;
        if(row[10]!="null"){
            Fields properties;if(!doc.get(row[10],properties)||properties.size()%2)return false;
            for(std::size_t i=0;i<properties.size();i+=2){
                std::uint32_t tag=0;if(!value32(properties[i],tag))return false;
                if(!tag&&!value32(properties[i+1],e.stream))return false;
            }
        }
        if(e.stream>=4||!(capture.streamMask&(1u<<e.stream)))return false;
        elements.push_back(e);
    }
    std::array<std::uint32_t,4> sizes{};
    std::vector<Component> components;
    for(std::uint32_t i=0;i<wire.count;++i){
        const auto d=wire.entry(i);
        if(!(capture.streamMask&(1u<<d.stream)))return false;
        for(unsigned c=0;c<4;++c)if(d.mask&(1u<<c)){
            const auto offset=sizes[d.slot];
            sizes[d.slot]+=4;
            if(d.reg==UINT32_MAX)continue;
            const Element *found=nullptr;
            for(const auto &e:elements)if(e.stream==d.stream&&d.reg>=e.start&&
                d.reg-e.start<e.rows&&c>=e.column&&c-e.column<e.columns){
                if(found)return false;found=&e;
            }
            if(!found)return false;
            components.push_back({found->id,d.reg-found->start,c-found->column,d.stream,d.slot,offset});
        }
    }
    const auto stride=layout.stride;
    const bool projectOutputs=!rasterized&&wire.requiresCapture()&&outputs.size()>1&&
        !(capture.streamMask&(capture.streamMask-1));
    if(domain||projectOutputs){
        const auto output=domain?doc.add({"i32 0","!\"ASB_STREAM_RECORD\"","i8 5","i8 0",doc.add({"i32 0"}),
            "i8 0","i32 1","i8 1","i32 0","i8 0","null"}):outputs.front();
        signatures[1]=doc.add({output});
        doc.set(entry[2],signatures);
        for(auto &line:doc.lines)if(begins(trim(line),"!dx.viewIdState = "))line.clear();
    }
    const std::string handle=rasterized?"%asb.query.so.handle":"%asb.query.handle";
    const auto write=[&](std::string &op,const std::string &stem,std::uint32_t offset,const std::string &value,
        const std::string &suffix={}){
        const auto address=stem+".address."+std::to_string(offset)+suffix;
        op+="  "+address+".raw = add i32 "+stem+".bytes, "+std::to_string(QueryCaptureDataOffset+offset)+"\n";
        op+="  "+address+" = select i1 "+stem+".valid, i32 "+address+".raw, i32 "+std::to_string(QueryCaptureSinkOffset)+"\n";
        op+="  call void @dx.op.bufferStore.i32(i32 69, %dx.types.Handle "+handle+", i32 "+address+
            ", i32 undef, i32 "+value+", i32 undef, i32 undef, i32 undef, i8 1)\n";
    };
    auto name=[](std::size_t i){return "%asb.query.so.payload."+std::to_string(i);};
    std::map<std::size_t,std::string> operations;
    for(std::size_t i=insertion;i<declaration;++i){
        const auto line=trim(doc.lines[i]);if(line=="}")break;
        const auto call=line.find("@dx.op.storeOutput.");
        if(call==std::string_view::npos||line.find("call void ")==std::string_view::npos)continue;
        const auto open=line.find('(',call);if(open==std::string_view::npos)return false;
        auto end=open+1;unsigned nesting=1;
        for(;end<line.size();++end){if(line[end]=='(')++nesting;else if(line[end]==')'&&!--nesting)break;}
        Fields args;std::uint32_t opcode=0,id=0,row=0,column=0;
        if(nesting||end>=line.size()||!tuple("!{"+std::string(line.substr(open+1,end-open-1))+"}",args)||
            args.size()!=5||!value32(args[0],opcode)||opcode!=5||!value32(args[1],id))return false;
        if(domain||(projectOutputs&&id!=elements.front().id))doc.lines[i].clear();
        bool used=false;for(const auto &c:components)used|=c.id==id;
        if(!used)continue;
        if(!value32(args[2],row)||!value8(args[3],column)||column>=4)return false;
        std::string value,op;
        if(args[4]=="float undef"||args[4]=="float poison")value="0";
        else if(begins(args[4],"float ")){
            value="%asb.query.so.bits."+std::to_string(i);
            op="  "+value+" = bitcast "+args[4]+" to i32\n";
        }else if(begins(args[4],"i32 "))value=args[4].substr(4);
        else return false;
        if(value=="undef"||value=="poison")value="0";
        bool selected=false;
        for(std::size_t j=0;j<components.size();++j){
            const auto &c=components[j];
            if(c.id!=id||c.row!=row||c.column!=column)continue;
            if(domain)write(op,"%asb.query.so",layout.payloadOffsets[c.slot]+c.offset,value,"."+std::to_string(i));
            else op+="  store i32 "+value+", i32* "+name(j)+", align 4\n";
            selected=true;
        }
        if(selected)operations[i]+=op;
    }
    std::string header="  %asb.query.so.header = call %dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32 68, %dx.types.Handle "+handle+", i32 "+
        std::to_string(QueryCaptureHeaderOffset)+", i32 undef)\n"+
        "  %asb.query.so.capacity = extractvalue %dx.types.ResRet.i32 %asb.query.so.header, 1\n"+
        "  %asb.query.so.stride = extractvalue %dx.types.ResRet.i32 %asb.query.so.header, 2\n"+
        "  %asb.query.so.layout = icmp eq i32 %asb.query.so.stride, "+std::to_string(stride)+"\n";
    if(domain){
        capture.rasterHeader=header+
            "  %asb.query.so.indexValid = icmp ult i32 %asb.query.low, %asb.query.so.capacity\n"
            "  %asb.query.so.valid = and i1 %asb.query.so.indexValid, %asb.query.so.layout\n"
            "  %asb.query.so.bytes = mul i32 %asb.query.low, "+std::to_string(stride)+"\n"
            "  %asb.query.so.next = add i32 %asb.query.low, 1\n"
            "  %asb.query.so.token = select i1 %asb.query.so.valid, i32 %asb.query.so.next, i32 0\n"
            "  call void @dx.op.storeOutput.i32(i32 5, i32 0, i32 0, i8 0, i32 %asb.query.so.token)\n";
        capture.operations=std::move(operations);
        capture.payload=true;
        return true;
    }
    std::string allocations="  %asb.query.so.emission = alloca i32, align 4\n";
    std::string init="  store i32 0, i32* %asb.query.so.emission, align 4\n";
    for(std::size_t j=0;j<components.size();++j){
        allocations+="  "+name(j)+" = alloca i32, align 4\n";
        init+="  store i32 0, i32* "+name(j)+", align 4\n";
    }
    const auto maximum=std::to_string(capture.maxVertices);
    const bool instanced=capture.instances>1;
    const std::string primitiveRange=instanced?"%asb.query.so.primitiveInRange":"%asb.query.so.inRange";
    header+="  %asb.query.so.primitive = call i32 @dx.op.primitiveID.i32(i32 108)\n";
    const bool drawInstanced=drawInstanceInput!=UINT32_MAX;
    if(drawInstanced){
        header+="  %asb.query.so.perDrawInstance = extractvalue %dx.types.ResRet.i32 %asb.query.so.header, 0\n"
            "  %asb.query.so.drawInstances = extractvalue %dx.types.ResRet.i32 %asb.query.so.header, 3\n"
            "  %asb.query.so.drawInstance = call i32 @dx.op.loadInput.i32(i32 4, i32 "+std::to_string(drawInstanceInput)+
            ", i32 0, i8 0, i32 0)\n"
            "  %asb.query.so.drawValid = icmp ult i32 %asb.query.so.drawInstance, %asb.query.so.drawInstances\n"
            "  %asb.query.so.drawLayout = and i1 %asb.query.so.drawValid, %asb.query.so.layout\n"
            "  %asb.query.so.safeDraw = select i1 %asb.query.so.drawValid, i32 %asb.query.so.drawInstance, i32 0\n"
            "  %asb.query.so.drawBase = mul i32 %asb.query.so.safeDraw, %asb.query.so.perDrawInstance\n"
            "  %asb.query.so.remaining = sub i32 %asb.query.so.capacity, %asb.query.so.drawBase\n"
            "  %asb.query.so.partial = icmp ult i32 %asb.query.so.remaining, %asb.query.so.perDrawInstance\n"
            "  %asb.query.so.drawLimit = select i1 %asb.query.so.partial, i32 %asb.query.so.remaining, i32 %asb.query.so.perDrawInstance\n";
    }
    header+="  %asb.query.so.primitives = udiv i32 "+std::string(drawInstanced?"%asb.query.so.drawLimit":"%asb.query.so.capacity")+", "+
            std::to_string(std::uint64_t(capture.instances)*capture.maxVertices)+"\n"+
        "  %asb.query.so.indexValid = icmp ult i32 %asb.query.so.primitive, %asb.query.so.primitives\n"+
        "  "+primitiveRange+" = and i1 %asb.query.so.indexValid, "+
            (drawInstanced?"%asb.query.so.drawLayout":"%asb.query.so.layout")+"\n"+
        "  %asb.query.so.safePrimitive = select i1 "+primitiveRange+", i32 %asb.query.so.primitive, i32 0\n";
    if(instanced){
        const auto instances=std::to_string(capture.instances);
        header+="  %asb.query.so.instance = call i32 @dx.op.gsInstanceID.i32(i32 100)\n"
            "  %asb.query.so.instanceValid = icmp ult i32 %asb.query.so.instance, "+instances+"\n"+
            "  %asb.query.so.inRange = and i1 %asb.query.so.primitiveInRange, %asb.query.so.instanceValid\n"+
            "  %asb.query.so.safeInstance = select i1 %asb.query.so.instanceValid, i32 %asb.query.so.instance, i32 0\n"+
            "  %asb.query.so.firstInvocation = mul i32 %asb.query.so.safePrimitive, "+instances+"\n"+
            "  %asb.query.so.invocation = add i32 %asb.query.so.firstInvocation, %asb.query.so.safeInstance\n"+
            "  %asb.query.so.base = mul i32 %asb.query.so.invocation, "+maximum+"\n";
    }else{
        header+="  %asb.query.so.base = mul i32 %asb.query.so.safePrimitive, "+maximum+"\n";
    }
    for(const auto &[line,stream]:capture.emissions){
        const auto stem="%asb.query.so.record."+std::to_string(line);
        auto &op=operations[line];
        op+="  "+stem+".emit = load i32, i32* %asb.query.so.emission, align 4\n";
        op+="  "+stem+".next = add i32 "+stem+".emit, 1\n";
        op+="  store i32 "+stem+".next, i32* %asb.query.so.emission, align 4\n";
        op+="  "+stem+".bounded = icmp ult i32 "+stem+".emit, "+maximum+"\n";
        op+="  "+stem+".valid = and i1 "+stem+".bounded, %asb.query.so.inRange\n";
        op+="  "+stem+".safeEmit = select i1 "+stem+".valid, i32 "+stem+".emit, i32 0\n";
        op+="  "+stem+".local = add i32 %asb.query.so.base, "+stem+".safeEmit\n";
        if(drawInstanced)op+="  "+stem+".index = add i32 "+stem+".local, %asb.query.so.drawBase\n";
        op+="  "+stem+".bytes = mul i32 "+stem+(drawInstanced?".index":".local")+", "+std::to_string(stride)+"\n";
        for(std::size_t j=0;j<components.size();++j){
            const auto &c=components[j];if(c.stream!=stream)continue;
            const auto value=stem+".value."+std::to_string(j);
            op+="  "+value+" = load i32, i32* "+name(j)+", align 4\n";
            write(op,stem,layout.payloadOffsets[c.slot]+c.offset,value);
        }
        if(capture.verticesPerPrimitive==1)write(op,stem,0,std::to_string(stream+1));
        else{
            op+="  "+stem+".strip = shl i32 %asb.query.so."+std::to_string(line)+".next, 3\n";
            op+="  "+stem+".marker = or i32 "+stem+".strip, "+std::to_string(stream+1)+"\n";
            write(op,stem,0,stem+".marker");
        }
    }
    for(auto &[line,op]:operations)capture.operations[line]+=std::move(op);
    capture.rasterAllocations+=allocations+init;
    capture.rasterHeader+=header;
    capture.payload=true;
    return true;
}

bool captureGeometryRasterPositions(const ModuleText &doc,const Fields &entry,
    std::size_t insertion,std::size_t declaration,GeometryStreamCapture &capture,bool geometryClip)
{
    if(!capture.maxVertices||capture.maxVertices>1024)return false;
    Fields signatures,outputs;
    if(entry[2]=="null"||!doc.get(entry[2],signatures)||signatures.size()!=3||signatures[1]=="null"||
        !doc.get(signatures[1],outputs))return false;
    struct Output {std::uint32_t stream,first,rows,columns;};
    std::map<std::uint32_t,Output> fields;
    std::array<std::uint32_t,4> clips{},masks{};
    std::uint32_t rasterMask=0,unsupported=0;
    for(const auto &ref:outputs){
        Fields row;std::uint32_t kind=0,id=0,stream=0;
        if(!doc.get(ref,row)||row.size()!=11||!value8(row[3],kind)||!value32(row[0],id))return false;
        if(kind!=3&&kind!=6&&kind!=7)continue;
        if(row[10]!="null"){
            Fields properties;if(!doc.get(row[10],properties)||properties.size()%2)return false;
            for(std::size_t i=0;i<properties.size();i+=2){
                std::uint32_t tag=0;if(!value32(properties[i],tag))return false;
                if(!tag&&!value32(properties[i+1],stream))return false;
            }
        }
        if(stream>=4||!(capture.streamMask&(1u<<stream)))return false;
        std::uint32_t component=0,rows=0,columns=0;
        if(kind==7||(kind==6&&!geometryClip)||!value8(row[2],component)||component!=9||
            !value32(row[6],rows)||!rows||!value8(row[7],columns)||!columns||columns>4||
            (kind==3&&((rasterMask&(1u<<stream))||rows!=1||columns!=4))||
            (kind==6&&rows>(QueryGeometryMaxClipDistances-clips[stream])/columns)){
            unsupported|=1u<<stream;continue;
        }
        if(!fields.emplace(id,Output{stream,kind==3?0u:4+clips[stream],rows,columns}).second)return false;
        if(kind==3)rasterMask|=1u<<stream;
        else clips[stream]+=rows*columns;
    }
    rasterMask&=~unsupported;
    if(!rasterMask)return false;
    auto slotName=[](std::uint32_t stream,unsigned vertex,unsigned component){
        return "%asb.query.gs.pos."+std::to_string(stream)+"."+std::to_string(vertex)+"."+std::to_string(component);
    };
    std::map<std::size_t,std::pair<unsigned,std::string>> stores;
    for(std::size_t i=insertion;i<declaration;++i){
        const auto line=std::string_view(doc.lines[i]);if(trim(line)=="}")break;
        const auto call=line.find("@dx.op.storeOutput.f32(");
        if(call==std::string_view::npos)continue;
        const auto open=line.find('(',call);std::size_t end=open+1;unsigned nesting=1;
        for(;end<line.size();++end){if(line[end]=='(')++nesting;else if(line[end]==')'&&!--nesting)break;}
        Fields args;std::uint32_t opcode=0,id=0,row=0,column=0;
        if(nesting||end>=line.size()||!tuple("!{"+std::string(line.substr(open+1,end-open-1))+"}",args)||
            args.size()!=5||!value32(args[0],opcode)||opcode!=5||!value32(args[1],id))return false;
        const auto field=fields.find(id);if(field==fields.end())continue;
        const auto &[stream,first,rows,columns]=field->second;
        if(!value32(args[2],row)||row>=rows||!value8(args[3],column)||column>=columns||!begins(args[4],"float ")){
            unsupported|=1u<<stream;continue;
        }
        column+=first+row*columns;
        const auto name="%asb.query.gs.bits."+std::to_string(i);
        stores.emplace(i,std::make_pair(stream,"  "+name+" = bitcast "+args[4]+" to i32\n  store i32 "+name+", i32* "+slotName(stream,0,column)+", align 4\n"));
        masks[stream]|=1u<<column;
    }
    for(unsigned stream=0;stream<4;++stream)if(masks[stream]!=(1u<<(4+clips[stream]))-1)unsupported|=1u<<stream;
    rasterMask&=~unsupported;if(!rasterMask)return false;
    for(unsigned stream=0;stream<4;++stream)if(rasterMask&(1u<<stream))
        capture.clipCount=std::max(capture.clipCount,clips[stream]);
    std::string allocas,initializers;
    for(unsigned stream=0;stream<4;++stream)if(rasterMask&(1u<<stream))
        for(unsigned v=0;v<capture.verticesPerPrimitive;++v)for(unsigned c=0;c<4+clips[stream];++c){
            const auto name=slotName(stream,v,c);allocas+="  "+name+" = alloca i32, align 4\n";
            initializers+="  store i32 0, i32* "+name+", align 4\n";
        }
    capture.rasterAllocations+=allocas+initializers;
    capture.rasterHeader+="  %asb.query.gs.header = call %dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32 68, %dx.types.Handle %asb.query.handle, i32 "+
        std::to_string(QueryCaptureHeaderOffset)+", i32 undef)\n"+
        "  %asb.query.gs.capacity = extractvalue %dx.types.ResRet.i32 %asb.query.gs.header, 1\n"
        "  %asb.query.gs.stream = extractvalue %dx.types.ResRet.i32 %asb.query.gs.header, 2\n"
        "  %asb.query.gs.mode = extractvalue %dx.types.ResRet.i32 %asb.query.gs.header, 3\n"
        "  %asb.query.gs.enabled = icmp eq i32 %asb.query.gs.mode, 0\n";
    for(auto &store:stores)if(rasterMask&(1u<<store.second.first))capture.operations[store.first]+=std::move(store.second.second);
    for(const auto &[line,stream]:capture.emissions){
        if(!(rasterMask&(1u<<stream)))continue;
        const auto stem="%asb.query.gs.emit."+std::to_string(line),complete="%asb.query.so."+std::to_string(line)+".complete";
        auto &op=capture.operations[line];
        op+="  "+stem+".selected = icmp eq i32 %asb.query.gs.stream, "+std::to_string(stream)+"\n";
        op+="  "+stem+".active = and i1 "+stem+".selected, %asb.query.gs.enabled\n";
        op+="  "+stem+".nonempty = icmp ne i32 %asb.query.gs.capacity, 0\n";
        op+="  "+stem+".capture = and i1 "+stem+".active, "+stem+".nonempty\n";
        op+="  "+stem+".eligible = and i1 "+stem+".capture, "+complete+"\n";
        op+="  "+stem+".increment = zext i1 "+stem+".eligible to i32\n";
        op+="  "+stem+".slot = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle %asb.query.handle, i32 0, i32 "+
            std::to_string(QueryCaptureHeaderOffset)+", i32 undef, i32 undef, i32 "+stem+".increment)\n";
        op+="  "+stem+".inRange = icmp ult i32 "+stem+".slot, %asb.query.gs.capacity\n";
        op+="  "+stem+".valid = and i1 "+stem+".eligible, "+stem+".inRange\n";
        op+="  "+stem+".safe = select i1 "+stem+".valid, i32 "+stem+".slot, i32 0\n";
        op+="  "+stem+".bytes = mul i32 "+stem+".safe, "+std::to_string(queryGeometryRecordStride(capture.clipCount))+"\n";
        auto write=[&](unsigned relative,unsigned mask,const std::array<std::string,4> &values){
            const auto address=stem+".address."+std::to_string(relative);
            op+="  "+address+".raw = add i32 "+stem+".bytes, "+std::to_string(QueryCaptureDataOffset+relative)+"\n";
            op+="  "+address+" = select i1 "+stem+".valid, i32 "+address+".raw, i32 "+std::to_string(QueryCaptureSinkOffset)+"\n";
            op+="  call void @dx.op.bufferStore.i32(i32 69, %dx.types.Handle %asb.query.handle, i32 "+address+", i32 undef";
            for(const auto &value:values)op+=", i32 "+value;
            op+=", i8 "+std::to_string(mask)+")\n";
        };
        write(0,15,{std::to_string(capture.verticesPerPrimitive),"1","0","0"});
        std::array<std::array<std::string,4+QueryGeometryMaxClipDistances>,3> prior{};
        for(unsigned v=0;v<capture.verticesPerPrimitive;++v)for(unsigned c=0;c<4+clips[stream];++c){
            prior[v][c]=stem+".value."+std::to_string(v)+"."+std::to_string(c);
            op+="  "+prior[v][c]+" = load i32, i32* "+slotName(stream,v,c)+", align 4\n";
        }
        for(unsigned v=0;v<capture.verticesPerPrimitive;++v){
            const auto &p=prior[capture.verticesPerPrimitive-1-v];
            write(QueryMeshRecordHeaderBytes+v*QueryMeshVertexBytes,15,{p[0],p[1],p[2],p[3]});
        }
        write(QueryMeshRecordHeaderBytes+3*QueryMeshVertexBytes,7,{"0","1","2","undef"});
        for(unsigned plane=0;plane<capture.clipCount;++plane){
            std::array<std::string,4> distances{"0","0","0","0"};
            if(plane<clips[stream])for(unsigned v=0;v<capture.verticesPerPrimitive;++v)
                distances[v]=prior[capture.verticesPerPrimitive-1-v][4+plane];
            write(queryGeometryRecordStride(plane),15,distances);
        }
        for(unsigned v=1;v<capture.verticesPerPrimitive;++v)for(unsigned c=0;c<4+clips[stream];++c)
            op+="  store i32 "+prior[v-1][c]+", i32* "+slotName(stream,v,c)+", align 4\n";
    }
    capture.rasterMask=rasterMask;return true;
}

// Extend the packed input scalar dependency table without changing any
// original output dependency. The added system IDs only address the
// private query storage, not the application's original outputs.
bool extendViewState(ModuleText &doc,std::uint32_t newInputs)
{
    if(!doc.has("!dx.viewIdState"))return true;
    Fields refs,node;
    if(!doc.get("!dx.viewIdState",refs)||refs.size()!=1||!doc.get(refs[0],node)||node.size()!=1)return false;
    const auto &array=node[0];
    const auto firstEnd=array.find(']'),start=array.find('[',firstEnd==std::string::npos?0:firstEnd+1);
    if(start==std::string::npos||array.back()!=']')return false;
    Fields values;if(!tuple("!{"+array.substr(start+1,array.size()-start-2)+"}",values)||values.size()<2)return false;
    std::uint32_t oldInputs=0,outputs=0;
    if(!value32(values[0],oldInputs)||!value32(values[1],outputs)||newInputs<oldInputs)return false;
    const auto words=(std::uint64_t(outputs)+31)/32;
    const auto basic=2+(std::uint64_t(oldInputs)*words);
    if(values.size()!=basic&&values.size()!=basic+words)return false;
    if(std::uint64_t(newInputs-oldInputs)*words>65536)return false;
    values[0]="i32 "+std::to_string(newInputs);
    values.insert(values.end(),static_cast<std::size_t>((newInputs-oldInputs)*words),"i32 0");
    std::string packed="["+std::to_string(values.size())+" x i32] [";
    for(std::size_t i=0;i<values.size();++i){if(i)packed+=", ";packed+=values[i];}
    packed+="]";doc.set(refs[0],{packed});return true;
}

bool findOrAddVertexSystemInputs(ModuleText &doc,Fields &entry,std::uint32_t *vertexId,std::uint32_t *instanceId)
{
    Fields signatures,inputs;
    if(entry[2]=="null"||!doc.get(entry[2],signatures)||signatures.size()!=3)return false;
    if(signatures[0]!="null"&&!doc.get(signatures[0],inputs))return false;
    std::uint32_t nextId=0,nextRow=0;
    bool normalized=false;
    for(auto &ref:inputs){
        Fields row;std::uint32_t semantic=0,id=0,rows=0,start=0;
        if(!doc.get(ref,row)||row.size()!=11||!value32(row[0],id)||id==UINT32_MAX||
            !value8(row[3],semantic)||!value32(row[6],rows)||!value32(row[8],start))return false;
        nextId=std::max(nextId,id+1);
        if(start<=UINT32_MAX-rows&&start<32)nextRow=std::max(nextRow,start+rows);
        auto *system=semantic==1?vertexId:semantic==2?instanceId:nullptr;
        if(system){
            *system=id;
            if(row[5]!="i8 0"){
                row[5]="i8 0";
                ref=doc.add(row);normalized=true;
            }
        }
    }
    bool added=false;
    auto addSystem=[&](std::uint32_t &id,const char *name,std::uint32_t semantic){
        if(id!=UINT32_MAX)return true;
        if(nextRow>=32||nextId==UINT32_MAX)return false;
        id=nextId++;const auto index=doc.add({"i32 0"});
        inputs.push_back(doc.add({"i32 "+std::to_string(id),"!\""+std::string(name)+"\"","i8 5",
            "i8 "+std::to_string(semantic),index,"i8 0","i32 1","i8 1","i32 "+std::to_string(nextRow++),"i8 0","null"}));
        added=true;return true;
    };
    if((vertexId&&!addSystem(*vertexId,"SV_VertexID",1))||
        (instanceId&&!addSystem(*instanceId,"SV_InstanceID",2)))return false;
    if(added&&!extendViewState(doc,(nextRow-1)*4+1))return false;
    if(added||normalized){
        signatures[0]=doc.add(inputs);
        doc.set(entry[2],signatures);
    }
    return true;
}

bool captureVertex(ModuleText &doc,Fields &entry,std::size_t insertion,std::size_t declaration,VertexCapture &capture)
{
    Fields signatures,outputs;
    if(entry[2]=="null"||!doc.get(entry[2],signatures)||signatures.size()!=3||signatures[1]=="null"||
        !doc.get(signatures[1],outputs))return false;
    for(const auto &ref:outputs){
        Fields row;std::uint32_t semantic=0,id=0,rows=0,cols=0;
        if(!doc.get(ref,row)||row.size()!=11||!value32(row[0],id)||!value8(row[3],semantic)||
            !value32(row[6],rows)||!value8(row[7],cols))return false;
        // Clip/cull distances must be captured as well before claiming
        // this variant supports their actual additional clipping planes.
        if(semantic==6||semantic==7)return false;
        if(semantic==3){if(rows!=1||cols!=4||capture.positionId!=UINT32_MAX)return false;capture.positionId=id;}
    }
    if(capture.positionId==UINT32_MAX||
        !findOrAddVertexSystemInputs(doc,entry,&capture.vertexId,&capture.instanceId))return false;
    // Preserve original stores and capture the actual homogeneous
    // SV_Position values alongside them. No synthetic vertex positions.
    unsigned mask=0;
    for(std::size_t i=insertion;i<declaration;++i){
        const auto line=std::string_view(doc.lines[i]);
        if(trim(line)=="}")break;
        const auto call=line.find("@dx.op.storeOutput.f32(");
        if(call==std::string_view::npos)continue;
        const auto start=line.find('(',call);
        std::size_t end=start+1;unsigned nesting=1;
        for(;end<line.size();++end){
            if(line[end]=='(')++nesting;
            else if(line[end]==')'&&!--nesting)break;
        }
        if(nesting||end>=line.size())return false;
        Fields operands;if(!tuple("!{"+std::string(line.substr(start+1,end-start-1))+"}",operands)||operands.size()!=5)
            return false;
        std::uint32_t id=0,row=0,component=0;
        if(!value32(operands[1],id))return false;
        if(id!=capture.positionId)continue;
        if(!value32(operands[2],row)||row||!value8(operands[3],component)||component>3||
            !begins(operands[4],"float "))return false;
        const auto suffix=std::to_string(i);
        std::string record="  %asb.query.pos.bits."+suffix+" = bitcast "+operands[4]+" to i32\n";
        record+="  %asb.query.pos.offset."+suffix+" = add i32 %asb.query.capture.offset, "+std::to_string(component*4)+"\n";
        record+="  call void @dx.op.bufferStore.i32(i32 69, %dx.types.Handle %asb.query.handle, i32 %asb.query.pos.offset."+
            suffix+", i32 undef, i32 %asb.query.pos.bits."+suffix+", i32 undef, i32 undef, i32 undef, i8 1)\n";
        capture.stores.emplace(i,std::move(record));mask|=1u<<component;
    }
    return mask==15;
}
}

static bool pruneShaderOutputModule(std::string_view original,bool dualSource,
    std::uint32_t omitted,std::string &variant,std::uint32_t &removedAspects,bool *earlyDepthRequired=nullptr,
    ShaderStage stage=ShaderStage::Fragment,std::uint32_t retainedRows=0,std::uint32_t stream=UINT32_MAX)
{
    removedAspects=0;
    if(earlyDepthRequired)*earlyDepthRequired=false;
    const bool vertex=stage==ShaderStage::Vertex;
    const auto shader=vertex?"!\"vs\"":stage==ShaderStage::Geometry?"!\"gs\"":stage==ShaderStage::Hull?"!\"hs\"":stage==ShaderStage::Domain?"!\"ds\"":"!\"ps\"";
    if(stage==ShaderStage::Hull&&original.find("@dx.op.loadOutputControlPoint.")!=std::string_view::npos)return false;
    ModuleText doc(original);Fields modelName,model,entries,entry,signatures,outputs;
    if(!doc.get("!dx.shaderModel",modelName)||modelName.size()!=1||
       !doc.get(modelName[0],model)||model.size()!=3||model[0]!=shader||
       !doc.get("!dx.entryPoints",entries)||entries.size()!=1||
       !doc.get(entries[0],entry)||entry.size()!=5||!doc.get(entry[2],signatures)||
       signatures.size()!=3||!doc.get(signatures[1],outputs))return false;
    if(earlyDepthRequired){
        Fields properties;
        if(entry[4]=="null"||!doc.get(entry[4],properties)||properties.size()%2)return false;
        bool early=false;
        for(std::size_t i=0;i<properties.size();i+=2){
            std::uint32_t tag=0;if(!value32(properties[i],tag))return false;
            if(tag==0){
                std::uint64_t flags=0;if(!value64(properties[i+1],flags))return false;
                early=(flags&8u)!=0;break;
            }
        }
        if(!early)return false;
    }
    const bool selectStream=stream!=UINT32_MAX;
    if(selectStream){
        GeometryStreamCapture capture;
        if(stage!=ShaderStage::Geometry||stream>=4||!geometryStreamState(doc,entry,capture)||
            !(capture.streamMask&(1u<<stream))||capture.verticesPerPrimitive!=1)return false;
        Fields props;
        if(!doc.get(entry[4],props)||props.size()%2)return false;
        for(std::size_t i=0;i<props.size();i+=2){
            if(props[i]!="i32 1")continue;
            Fields state;
            if(!doc.get(props[i+1],state)||state.size()!=5)return false;
            state[2]="i32 1";
            doc.set(props[i+1],state);
        }
    }
    struct Mapping{std::uint32_t id;bool removed;};
    std::map<std::uint32_t,Mapping> outputIds;Fields retained;
    std::uint32_t oldScalars=0,newScalars=0;std::array<std::uint32_t,8> active{};
    bool removed=false,packedRemoved=false;
    for(const auto &ref:outputs){
        Fields element;std::uint32_t id=0,rows=0,cols=0,startRow=0,startCol=0,kind=0;
        if(!doc.get(ref,element)||element.size()!=11||!value32(element[0],id)||
            !value8(element[3],kind)||!value32(element[6],rows)||!value8(element[7],cols)||
            !value32(element[8],startRow)||
            (!value8(element[9],startCol)&&!(startRow==UINT32_MAX&&element[9]=="i8 -1"))||
            !rows||!cols||cols>4)return false;
        bool drop=retainedRows?(!kind&&startRow>=retainedRows):vertex;
        if(selectStream){
            std::uint32_t source=0;
            if(element[10]!="null"){
                Fields attributes;
                if(!doc.get(element[10],attributes)||attributes.size()%2)return false;
                for(std::size_t n=0;n<attributes.size();n+=2){
                    if(attributes[n]!="i32 0")continue;
                    if(!value32(attributes[n+1],source)||source>=4)return false;
                    attributes.erase(attributes.begin()+n,attributes.begin()+n+2);
                    element[10]=attributes.empty()?"null":doc.add(attributes);
                    break;
                }
            }
            drop|=source!=stream;
        }
        // SemanticKind::Target is 16 in Microsoft's DXIL metadata.
        if(!vertex&&dualSource&&kind==16){
            Fields indices;std::uint32_t slot=0;
            if(!doc.get(element[4],indices)||indices.size()!=1||!value32(indices[0],slot)||slot>=8)return false;
            drop=slot>=2;
        }else if(!vertex&&(omitted&FragmentOmitDepth)&&kind>=17&&kind<=19){
            drop=true;removedAspects|=FragmentOmitDepth;
        }else if(!vertex&&(omitted&FragmentOmitStencil)&&kind==20){
            drop=true;removedAspects|=FragmentOmitStencil;
        }
        if(startRow!=UINT32_MAX){
            packedRemoved|=drop;
            if(startRow>=64||rows>64-startRow||startCol>=4||cols>4-startCol)return false;
            const auto end=(startRow+rows-1)*4+startCol+cols;
            oldScalars=std::max(oldScalars,end);
            if(!drop){
                newScalars=std::max(newScalars,end);
                for(std::uint32_t r=0;r<rows;++r)for(std::uint32_t c=0;c<cols;++c){
                    const auto bit=(startRow+r)*4+startCol+c;
                    active[bit/32]|=1u<<(bit%32);
                }
            }
        }
        if(!outputIds.emplace(id,Mapping{static_cast<std::uint32_t>(retained.size()),drop}).second)return false;
        if(drop){removed=true;if(earlyDepthRequired)*earlyDepthRequired=true;continue;}
        element[0]="i32 "+std::to_string(retained.size());doc.set(ref,element);retained.push_back(ref);
    }
    if(!removed||((dualSource||selectStream)&&retained.empty()))return false;
    if(retained.empty()){
        signatures[1]="null";
        if(signatures[0]=="null"&&signatures[2]=="null"){
            entry[2]="null";doc.set(entries[0],entry);
        }else doc.set(entry[2],signatures);
    }else doc.set(signatures[1],retained);
    if((removedAspects&FragmentOmitStencil)&&entry[4]!="null"){
        Fields properties;if(!doc.get(entry[4],properties)||properties.size()%2)return false;
        for(std::size_t i=0;i<properties.size();i+=2){
            std::uint32_t tag=0;if(!value32(properties[i],tag))return false;
            if(tag==0){
                std::uint64_t flags=0;if(!value64(properties[i+1],flags))return false;
                properties[i+1]="i64 "+std::to_string(flags&~(1ull<<11));break;
            }
        }
        doc.set(entry[4],properties);
    }
    for(auto &line:doc.lines){
        const auto view=trim(line);
        if(selectStream&&!begins(view,"declare ")&&(view.find("@dx.op.emitStream(")!=std::string_view::npos||
            view.find("@dx.op.cutStream(")!=std::string_view::npos||view.find("@dx.op.emitThenCutStream(")!=std::string_view::npos)){
            const auto begin=line.find(", i8 "),end=line.find(')',begin);
            std::uint32_t source=0;
            if(begin==std::string::npos||end==std::string::npos||
                !value8(std::string_view(line).substr(begin+1,end-begin-1),source))return false;
            if(source!=stream)line.clear();
            else line.replace(begin+1,end-begin-1," i8 0");
            continue;
        }
        if(!begins(view,"call void @dx.op.storeOutput.")&&!begins(view,"tail call void @dx.op.storeOutput."))continue;
        const auto open=line.find('('),first=line.find(',',open),next=line.find(',',first+1);
        if(open==std::string::npos||first==std::string::npos||next==std::string::npos)return false;
        std::uint32_t opcode=0,id=0;
        if(!value32(std::string_view(line).substr(open+1,first-open-1),opcode)||opcode!=5||
            !value32(std::string_view(line).substr(first+1,next-first-1),id))return false;
        const auto it=outputIds.find(id);if(it==outputIds.end())return false;
        if(it->second.removed)line.clear();
        else if(it->second.id!=id)line.replace(first+1,next-first-1," i32 "+std::to_string(it->second.id));
    }
    if(retainedRows||selectStream){
        for(auto &line:doc.lines)if(begins(trim(line),"!dx.viewIdState = "))line.clear();
    }else if(packedRemoved&&doc.has("!dx.viewIdState")){
        Fields viewNames,node;
        if(!doc.get("!dx.viewIdState",viewNames)||viewNames.size()!=1||!doc.get(viewNames[0],node)||node.size()!=1)return false;
        auto data=std::string_view(node[0]);const auto typeEnd=data.find(']');
        if(data.empty()||data.front()!='['||typeEnd==std::string_view::npos)return false;
        const auto x=data.find(" x i32");std::uint32_t count=0;
        if(x==std::string_view::npos||x>=typeEnd||!number(data.substr(1,x-1),count)||count<2||count>65536)return false;
        auto values=trim(data.substr(typeEnd+1));
        if(values.size()<2||values.front()!='['||values.back()!=']')return false;
        values.remove_prefix(1);values.remove_suffix(1);std::vector<std::uint32_t> words;
        while(!values.empty()){
            const auto comma=values.find(',');std::uint32_t value=0;
            if(!value32(values.substr(0,comma),value))return false;
            words.push_back(value);if(comma==std::string_view::npos)break;values.remove_prefix(comma+1);
        }
        if(words.size()!=count||words[1]!=oldScalars||!oldScalars)return false;
        const auto oldStride=(oldScalars+31)/32,newStride=(newScalars+31)/32;
        if((count-2)%oldStride)return false;
        const auto matrixRows=(count-2)/oldStride;
        if(matrixRows!=words[0]&&matrixRows!=std::uint64_t(words[0])+1)return false;
        std::vector<std::uint32_t> compact{words[0],newScalars};
        for(std::uint32_t r=0;r<matrixRows;++r)for(std::uint32_t w=0;w<newStride;++w)
            compact.push_back(words[2+r*oldStride+w]&active[w]);
        std::string result="["+std::to_string(compact.size())+" x i32] [";
        for(std::size_t i=0;i<compact.size();++i){if(i)result+=", ";result+="i32 "+std::to_string(static_cast<std::int32_t>(compact[i]));}
        result+="]";doc.set(viewNames[0],{result});
    }
    for(auto &line:doc.lines){
        const auto text=trim(line);
        if(!begins(text,"declare "))continue;
        const auto start=text.find("@dx.op."),end=text.find('(',start);
        if(start==std::string_view::npos||end==std::string_view::npos)continue;
        const auto name=text.substr(start,end-start);
        const bool used=std::any_of(doc.lines.begin(),doc.lines.end(),[&](const auto &other){
            return &other!=&line&&other.find(name)!=std::string::npos;
        });
        if(!used)line.clear();
    }
    variant.clear();for(const auto &line:doc.lines){variant+=line;variant+='\n';}return true;
}

bool pruneDualSourceModule(std::string_view original,std::string &variant)
{
    std::uint32_t removed=0;return pruneShaderOutputModule(original,true,0,variant,removed);
}

bool pruneAttachmentOutputModule(std::string_view original,std::uint32_t omitted,std::string &variant,std::uint32_t &removed)
{
    return omitted&&!(omitted&~FragmentOmitMask)&&pruneShaderOutputModule(original,false,omitted,variant,removed);
}

bool pruneEarlyDepthOutputModule(std::string_view original,std::string &variant,bool &required)
{
    std::uint32_t removed=0;
    return pruneShaderOutputModule(original,false,FragmentOmitMask,variant,removed,&required);
}

bool pruneStageOutputModule(std::string_view original,ShaderStage stage,std::string &variant,std::uint32_t retainedRows,std::uint32_t stream)
{
    std::uint32_t removed=0;
    return (stage==ShaderStage::Vertex||(stage==ShaderStage::Hull&&retainedRows)||(stage==ShaderStage::Geometry&&(stream<4||retainedRows)))&&
        pruneShaderOutputModule(original,false,0,variant,removed,nullptr,stage,retainedRows,stream);
}

bool projectOutputComponentModule(std::string_view original,std::uint32_t projection,std::string_view registers,std::string &variant)
{
    variant.clear();
    const bool vertex=!registers.empty();
    if(vertex&&(registers.size()!=128||projection))return false;
    const auto signedness=projection&0xffffu,widths=projection>>16;
    ModuleText doc(original);Fields models,model,entries,entry,signatures,outputs;
    if(!doc.get("!dx.shaderModel",models)||models.size()!=1||
        !doc.get(models[0],model)||model.size()!=3||model[0]!=(vertex?"!\"vs\"":"!\"ps\"")||
        !doc.get("!dx.entryPoints",entries)||entries.size()!=1||
        !doc.get(entries[0],entry)||entry.size()!=5||!doc.get(entry[2],signatures)||
        signatures.size()!=3||!doc.get(signatures[1],outputs))return false;
    std::uint32_t changed=0,projectedWidths=0;
    std::set<std::uint32_t> floatOutputs,integerOutputs;
    std::map<std::uint32_t,unsigned> signedOutputs;
    for(const auto &ref:outputs){
        Fields element,indices;
        std::uint32_t kind=0,component=0,slot=0;
        if(!doc.get(ref,element)||element.size()!=11||!value8(element[3],kind)||!value8(element[2],component))return false;
        if(kind!=(vertex?0u:16u))continue;
        std::uint32_t target=0,width=0;
        if(vertex){
            std::uint32_t reg=0,col=0,rows=0;
            if(!value32(element[8],reg)||!value8(element[9],col)||reg>=32||col>=4||!value32(element[6],rows))return false;
            slot=4*reg+col;
            target=static_cast<unsigned char>(registers[slot]);
            if(target&&rows!=1)return false;
        }else{
            if(!doc.get(element[4],indices)||indices.size()!=1||!value32(indices[0],slot)||slot>=8)return false;
            target=(signedness>>(2*slot))&3u;
            width=(widths>>(2*slot))&3u;
        }
        if(!target&&!width)continue;
        if(target>(vertex?3u:2u)||width>2||(component!=4&&component!=5&&component!=9))return false;
        const auto type=target?(target==1?5u:target==2?4u:9u):component;
        std::uint32_t id=0;
        if(!value32(element[0],id))return false;
        if(width){
            if(type!=4||!signedOutputs.emplace(id,width==1?8u:16u).second)return false;
            projectedWidths|=width<<(2*slot);
        }
        if(!target)continue;
        if(type==component)return false;
        if(component==9&&!floatOutputs.insert(id).second)return false;
        if(type==9&&!integerOutputs.insert(id).second)return false;
        element[2]="i8 "+std::to_string(type);doc.set(ref,element);
        if(vertex)++changed;
        else changed|=target<<(2*slot);
    }
    if(vertex){
        if(changed!=std::count_if(registers.begin(),registers.end(),[](char type){return type!=0;}))return false;
    }else if(changed!=signedness||projectedWidths!=widths)return false;
    if(!floatOutputs.empty()||!integerOutputs.empty()||!signedOutputs.empty()){
        if(original.find("%asb.integer.output.")!=std::string_view::npos)return false;
        for(std::size_t i=0;i<doc.lines.size();++i){
            auto &line=doc.lines[i];
            const auto code=trim(line);
            const bool floating=begins(code,"call void @dx.op.storeOutput.f32(");
            if(!floating&&!begins(code,"call void @dx.op.storeOutput.i32("))continue;
            const auto open=line.find('('),end=line.find(')',open);
            Fields args;std::uint32_t opcode=0,id=0;
            if(end==std::string::npos||!tuple("!{"+line.substr(open+1,end-open-1)+"}",args)||
                args.size()!=5||!value32(args[0],opcode)||opcode!=5||!value32(args[1],id))return false;
            const bool bitcast=floatOutputs.count(id)!=0;
            const bool toFloat=integerOutputs.count(id)!=0;
            const auto clamp=signedOutputs.find(id);
            if(!bitcast&&!toFloat&&clamp==signedOutputs.end())continue;
            if(floating!=bitcast||!begins(args[4],bitcast?"float ":"i32 "))return false;
            const auto name="%asb.integer.output."+std::to_string(i);
            if(toFloat){
                line="  "+name+" = bitcast "+args[4]+" to float\n  call void @dx.op.storeOutput.f32("+
                    args[0]+", "+args[1]+", "+args[2]+", "+args[3]+", float "+name+")";
                continue;
            }
            std::string prefix,value=args[4];
            if(bitcast){
                prefix="  "+name+" = bitcast "+value+" to i32\n";
                value="i32 "+name;
            }
            if(clamp!=signedOutputs.end()){
                const auto bound=1u<<(clamp->second-1);
                prefix+="  "+name+".lower = call i32 @dx.op.binary.i32(i32 37, "+value+", i32 -"+std::to_string(bound)+")\n"+
                    "  "+name+".upper = call i32 @dx.op.binary.i32(i32 38, i32 "+name+".lower, i32 "+std::to_string(bound-1)+")\n";
                value="i32 "+name+".upper";
            }
            line=prefix+"  call void @dx.op.storeOutput.i32("+args[0]+", "+args[1]+", "+args[2]+", "+args[3]+", "+value+")";
        }
    }
    bool binaryDeclaration=signedOutputs.empty()||original.find("declare i32 @dx.op.binary.i32(")!=std::string_view::npos;
    bool declaration=floatOutputs.empty()||original.find("declare void @dx.op.storeOutput.i32(")!=std::string_view::npos;
    bool floatDeclaration=integerOutputs.empty()||original.find("declare void @dx.op.storeOutput.f32(")!=std::string_view::npos;
    for(const auto &line:doc.lines){
        const auto code=trim(line);
        if(!floatDeclaration&&(begins(code,"attributes ")||begins(code,"!"))){
            variant+="declare void @dx.op.storeOutput.f32(i32, i32, i32, i8, float) nounwind\n";
            floatDeclaration=true;
        }
        if(!binaryDeclaration&&(begins(code,"attributes ")||begins(code,"!"))){
            variant+="declare i32 @dx.op.binary.i32(i32, i32, i32) nounwind readnone\n";
            binaryDeclaration=true;
        }
        if(!declaration&&(begins(code,"attributes ")||begins(code,"!"))){
            variant+="declare void @dx.op.storeOutput.i32(i32, i32, i32, i8, i32) nounwind\n";
            declaration=true;
        }
        variant+=line;variant+='\n';
    }
    return declaration&&binaryDeclaration&&floatDeclaration;
}

bool projectFramebufferLogicModule(std::string_view original,std::uint32_t operation,
    std::string_view widths,std::string &variant)
{
    variant.clear();
    if(widths.size()!=32||operation>15||original.find("%asb.logic.")!=std::string_view::npos)return false;
    for(const auto width:widths)if(static_cast<unsigned char>(width)>32)return false;
    ModuleText doc(original);
    Fields models,model,entries,entry,signatures,outputs;
    std::uint32_t major=0,minor=0;
    if(doc.next>UINT32_MAX-64||!doc.get("!dx.shaderModel",models)||models.size()!=1||
        !doc.get(models[0],model)||model.size()!=3||model[0]!="!\"ps\""||
        !value32(model[1],major)||major!=6||!value32(model[2],minor)||
        !doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entries[0],entry)||
        entry.size()!=5||!doc.get(entry[2],signatures)||signatures.size()!=3||
        !doc.get(signatures[1],outputs))return false;
    struct Output {std::vector<std::uint32_t> slots;std::uint32_t column,columns;};
    std::map<std::uint32_t,Output> targets;
    std::array<bool,8> active{};
    for(const auto &ref:outputs){
        Fields element,indices;
        std::uint32_t id=0,kind=0,type=0,rows=0,columns=0,column=0;
        if(!doc.get(ref,element)||element.size()!=11||!value8(element[3],kind))return false;
        if(kind!=16)continue;
        if(!value32(element[0],id)||!value8(element[2],type)||
            !value32(element[6],rows)||!value8(element[7],columns)||!value8(element[9],column)||
            !rows||rows>8||!columns||column>=4||columns>4-column||
            !doc.get(element[4],indices)||indices.size()!=rows)return false;
        Output output{{},column,columns};
        bool required=false;
        for(const auto &index:indices){
            std::uint32_t slot=0;
            if(!value32(index,slot)||slot>=8)return false;
            output.slots.push_back(slot);
            for(unsigned c=column;c<column+columns;++c)if(widths[slot*4+c]){
                active[slot]=true;required=true;
            }
        }
        if(required){
            if(type!=4&&type!=5)return false;
            if(!targets.emplace(id,std::move(output)).second)return false;
        }
    }
    if(targets.empty())return false;
    const bool fetch=operation>=4;
    const auto space=std::to_string(static_cast<std::int32_t>(framebufferFetchSpace));
    std::array<std::uint32_t,8> resourceIds{};
    std::string typeText,declText;
    const auto addType=[&](std::string_view name,std::string_view body){
        if(original.find(std::string(name)+" = type")==std::string_view::npos)
            typeText+=std::string(name)+" = type "+std::string(body)+"\n";
    };
    const auto declare=[&](std::string_view name,std::string_view signature){
        if(original.find(std::string(name)+"(")==std::string_view::npos)
            declText+="declare "+std::string(signature)+"\n";
    };
    if(fetch){
        Fields resourceNames,resources={"null","null","null","null"},srvs;
        std::string resourceNode;
        if(doc.has("!dx.resources")){
            if(!doc.get("!dx.resources",resourceNames)||resourceNames.size()!=1||
                !doc.get(resourceNames[0],resources)||resources.size()!=4||entry[3]!=resourceNames[0])return false;
            resourceNode=resourceNames[0];
        }else if(entry[3]!="null")return false;
        if(resources[0]!="null"&&!doc.get(resources[0],srvs))return false;
        std::uint32_t id=0;
        for(const auto &ref:srvs){
            Fields row;std::uint32_t existing=0,bindingSpace=0;
            if(!doc.get(ref,row)||row.size()!=9||!value32(row[0],existing)||
                !value32(row[3],bindingSpace)||existing>=UINT32_MAX-8||bindingSpace==framebufferFetchSpace)return false;
            id=std::max(id,existing+1);
        }
        const std::string type="%\"class.Texture2D<vector<unsigned int, 4> >\"";
        addType(type,"{ <4 x i32> }");
        const auto properties=doc.add({"i32 0","i32 5"});
        for(unsigned slot=0;slot<8;++slot)if(active[slot]){
            resourceIds[slot]=id++;
            srvs.push_back(doc.add({"i32 "+std::to_string(resourceIds[slot]),type+"* undef",
                "!\"ASB_Framebuffer\"","i32 "+space,"i32 "+std::to_string(slot),
                "i32 1","i32 2","i32 0",properties}));
        }
        if(resources[0]=="null")resources[0]=doc.add(srvs);else doc.set(resources[0],srvs);
        if(resourceNode.empty()){resourceNode=doc.add(resources);doc.set("!dx.resources",{resourceNode});}
        else doc.set(resourceNode,resources);
        entry[3]=resourceNode;doc.set(entries[0],entry);
        addType("%dx.types.Handle","{ i8* }");
        addType("%dx.types.ResRet.i32","{ i32, i32, i32, i32, i32 }");
        declare("@dx.op.textureLoad.i32","%dx.types.ResRet.i32 @dx.op.textureLoad.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i32) nounwind readonly");
        if(minor>=6){
            addType("%dx.types.ResBind","{ i32, i32, i32, i8 }");
            addType("%dx.types.ResourceProperties","{ i32, i32 }");
            declare("@dx.op.createHandleFromBinding","%dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1)");
            declare("@dx.op.annotateHandle","%dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties)");
        }else declare("@dx.op.createHandle","%dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1)");
    }
    std::uint32_t serial=0;
    bool changed=false;
    for(auto &line:doc.lines){
        const auto text=trim(line);
        if(!begins(text,"call void @dx.op.storeOutput.i32(")&&
            !begins(text,"tail call void @dx.op.storeOutput.i32("))continue;
        const auto open=line.find('('),end=line.find(')',open);
        Fields args;std::uint32_t opcode=0,id=0,row=0,column=0;
        if(end==std::string::npos||!tuple("!{"+line.substr(open+1,end-open-1)+"}",args)||
            args.size()!=5||!value32(args[0],opcode)||opcode!=5||!value32(args[1],id)||
            !value32(args[2],row)||!value8(args[3],column)||!begins(args[4],"i32 "))return false;
        const auto found=targets.find(id);
        if(found==targets.end())continue;
        const auto &output=found->second;
        if(row>=output.slots.size()||column>=output.columns)return false;
        const auto slot=output.slots[row],component=column+output.column;
        const auto width=static_cast<unsigned char>(widths[slot*4+component]);
        if(!width)continue;
        changed=true;
        std::string replacement;
        auto emit=[&](std::string value){
            const auto name="%asb.logic."+std::to_string(serial++);
            replacement+="  "+name+" = "+value+"\n";
            return name;
        };
        const auto mask=width==32?UINT32_MAX:(1u<<width)-1;
        const auto src=args[4].substr(4);
        std::string dst;
        if(fetch){
            const auto reg=std::to_string(slot);
            std::string handle;
            if(minor>=6){
                const auto raw=emit("call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 "+
                    reg+", i32 "+reg+", i32 "+space+", i8 0 }, i32 "+reg+", i1 false)");
                handle=emit("call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle "+raw+
                    ", %dx.types.ResourceProperties { i32 2, i32 1029 })");
            }else handle=emit("call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 "+
                std::to_string(resourceIds[slot])+", i32 "+reg+", i1 false)");
            const auto loaded=emit("call %dx.types.ResRet.i32 @dx.op.textureLoad.i32(i32 66, %dx.types.Handle "+
                handle+", i32 0, i32 0, i32 0, i32 undef, i32 0, i32 0, i32 undef)");
            dst=emit("extractvalue %dx.types.ResRet.i32 "+loaded+", "+std::to_string(component));
        }
        const auto op=[&](std::string_view name,const std::string &a,const std::string &b){
            return emit(std::string(name)+" i32 "+a+", "+b);
        };
        const auto invert=[&](const std::string &a){return op("xor",a,"-1");};
        std::string result;
        switch(operation){
        case 0:result="0";break;
        case 1:result="-1";break;
        case 2:result=src;break;
        case 3:result=invert(src);break;
        case 4:result=dst;break;
        case 5:result=invert(dst);break;
        case 6:result=op("and",src,dst);break;
        case 7:result=invert(op("and",src,dst));break;
        case 8:result=op("or",src,dst);break;
        case 9:result=invert(op("or",src,dst));break;
        case 10:result=op("xor",src,dst);break;
        case 11:result=invert(op("xor",src,dst));break;
        case 12:result=op("and",src,invert(dst));break;
        case 13:result=op("and",invert(src),dst);break;
        case 14:result=op("or",src,invert(dst));break;
        case 15:result=op("or",invert(src),dst);break;
        }
        if(width!=32)result=op("and",result,std::to_string(mask));
        line=replacement+"  call void @dx.op.storeOutput.i32("+args[0]+", "+args[1]+", "+args[2]+", "+
            args[3]+", i32 "+result+")";
    }
    if(!changed)return false;
    bool types=typeText.empty(),declared=declText.empty();
    for(const auto &line:doc.lines){
        const auto text=trim(line);
        if(!types&&(begins(text,"define ")||begins(text,"declare ")||begins(text,"@"))){
            variant+=typeText;types=true;
        }
        if(!declared&&(begins(text,"attributes ")||begins(text,"!"))){
            variant+=declText;declared=true;
        }
        variant+=line+"\n";
    }
    return types&&declared;
}

bool instrumentQueryModule(std::string_view original,ShaderStage stage,std::string &instrumented,std::uint32_t *variantFlags,
    bool afterCoverage,bool capturePosition,std::string_view logicalMask,std::string_view logicalVisibleSlot,std::string_view logicalAliveSlot,bool indexedCapture,bool meshCapture,bool geometryCapture,const StreamOutputWire *streamOutput,bool meshCullCapture,bool captureDrawInstance,bool geometryClip)
{
    instrumented.clear();
    if(!logicalMask.empty()&&(stage!=ShaderStage::Fragment||!afterCoverage))return false;
    const bool lateVisibility=!logicalVisibleSlot.empty();
    if(lateVisibility&&(logicalMask.empty()||logicalAliveSlot.empty()))return false;
    if(variantFlags)*variantFlags=0;
    const auto stageIndex=static_cast<std::uint32_t>(stage);
    if(stageIndex>=stageInfo.size()||original.empty()||original.find("%asb.query.")!=std::string_view::npos)return false;
    const bool rasterizedStreamOutput=streamOutput&&streamOutput->rasterizedStream!=UINT32_MAX;
    std::string limited;
    const bool domainCapture=streamOutput&&stage==ShaderStage::Domain;
    if(streamOutput&&!domainCapture&&limitGeometryEmissionsModule(original,limited))original=limited;
    ModuleText doc(original);Fields modelName,model,entryNames,entry;
    if(doc.next>UINT32_MAX-32||!doc.get("!dx.shaderModel",modelName)||modelName.size()!=1||
        !doc.get(modelName[0],model)||model.size()!=3||model[0]!="!\""+std::string(stageInfo[stageIndex].name)+"\"")return false;
    std::uint32_t major=0,minor=0;
    if(!value32(model[1],major)||!value32(model[2],minor)||major!=6)return false;
    if(!doc.get("!dx.entryPoints",entryNames)||entryNames.size()!=1||
        !doc.get(entryNames[0],entry)||entry.size()!=5)return false;
    const auto symbolAt=entry[0].find('@');
    if(symbolAt==std::string::npos)return false;
    const auto symbol=entry[0].substr(symbolAt);
    // Find the actual entry definition. Unnamed SSA slots keep their
    // numbering because all injected values carry explicit names.
    std::size_t insertion=doc.lines.size(),declaration=doc.lines.size(),types=doc.lines.size();
    for(std::size_t i=0;i<doc.lines.size();++i){
        const auto line=trim(doc.lines[i]);
        if(types==doc.lines.size()&&(begins(line,"define ")||begins(line,"declare ")||begins(line,"@")))types=i;
        if(declaration==doc.lines.size()&&(begins(line,"attributes #")||begins(line,"!")))declaration=i;
        if(begins(line,"define ")&&line.find(symbol+"(")!=std::string_view::npos&&line.back()=='{')insertion=i+1;
    }
    if(insertion==doc.lines.size()||types==doc.lines.size()||declaration==doc.lines.size()||insertion>=declaration)return false;
    while(insertion<declaration){
        const auto line=trim(doc.lines[insertion]);
        if(line.empty()||line.front()==';'||line.back()==':'||line.find(" = alloca ")!=std::string_view::npos)++insertion;
        else break;
    }
    if(insertion>=declaration)return false;
    std::size_t coverageSite=doc.lines.size();
    std::string coverageDiscard;
    if(afterCoverage){
        if(stage!=ShaderStage::Fragment)return false;
        for(std::size_t i=insertion;i<declaration;++i){
            const auto line=trim(doc.lines[i]);
            if(line=="}")break;
            if(!begins(line,"call void @dx.op.discard(")&&!begins(line,"tail call void @dx.op.discard("))continue;
            const auto open=line.find('('),close=line.find(')',open+1);
            Fields args;std::uint32_t opcode=0;
            if(close==std::string_view::npos||!tuple("!{"+std::string(line.substr(open+1,close-open-1))+"}",args)||
                args.size()!=2||!value32(args[0],opcode)||opcode!=82||!begins(args[1],"i1 "))return false;
            coverageSite=i;coverageDiscard=args[1].substr(3);break;
        }
        if(coverageSite==doc.lines.size())return false;
    }

    Fields resourceNames,resources={"null","null","null","null"},uavs;
    std::string resourceNode;
    if(doc.has("!dx.resources")){
        if(!doc.get("!dx.resources",resourceNames)||resourceNames.size()!=1||
            !doc.get(resourceNames[0],resources)||resources.size()!=4||entry[3]!=resourceNames[0])return false;
        resourceNode=resourceNames[0];
    }else if(entry[3]!="null")return false;
    if(resources[1]!="null"&&!doc.get(resources[1],uavs))return false;
    std::uint32_t id=0;
    for(const auto &ref:uavs){
        Fields row;std::uint32_t existing=0,space=0;
        if(!doc.get(ref,row)||row.size()!=11||!value32(row[0],existing)||!value32(row[3],space)||
            existing==UINT32_MAX||space==toolSpace||(!logicalMask.empty()&&space==logicalVisibilitySpace))return false;
        id=std::max(id,existing+1);
    }
    const auto newUav=doc.add({"i32 "+std::to_string(id),"%struct.RWByteAddressBuffer* undef",
        "!\"ASB_QueryCounter\"","i32 -2","i32 0","i32 1","i32 11","i1 false","i1 false","i1 false","null"});
    uavs.push_back(newUav);
    if(!logicalMask.empty()){
        if(id==UINT32_MAX)return false;
        uavs.push_back(doc.add({"i32 "+std::to_string(id+1),"%struct.RWByteAddressBuffer* undef",
            "!\"ASB_LogicalVisibility\"","i32 -14","i32 0","i32 1","i32 11","i1 false","i1 false","i1 false","null"}));
        if(variantFlags)*variantFlags|=QueryVariantLogicalVisibility;
    }else if(rasterizedStreamOutput){
        if(id==UINT32_MAX)return false;
        uavs.push_back(doc.add({"i32 "+std::to_string(id+1),"%struct.RWByteAddressBuffer* undef",
            "!\"ASB_StreamOutputCapture\"","i32 -2","i32 1","i32 1","i32 11","i1 false","i1 false","i1 false","null"}));
    }
    if(resources[1]=="null")resources[1]=doc.add(uavs);else doc.set(resources[1],uavs);
    if(resourceNode.empty()){resourceNode=doc.add(resources);doc.set("!dx.resources",{resourceNode});}
    else doc.set(resourceNode,resources);
    entry[3]=resourceNode;
    {
        std::uint64_t requiredFlags=1ull<<4;
        if(stage!=ShaderStage::Fragment&&stage!=ShaderStage::Compute&&stage!=ShaderStage::Mesh&&stage!=ShaderStage::Amplification)
            requiredFlags|=1ull<<16;
        Fields props;if(entry[4]!="null"&&!doc.get(entry[4],props))return false;
        if(props.size()%2)return false;
        bool found=false;
        for(std::size_t i=0;i<props.size();i+=2){
            std::uint32_t tag=0;if(!value32(props[i],tag))return false;
            if(!tag){std::uint64_t flags=0;if(!value64(props[i+1],flags))return false;
                props[i+1]="i64 "+std::to_string(flags|requiredFlags);found=true;break;}
        }
        if(!found){props.insert(props.begin(),{"i32 0","i64 "+std::to_string(requiredFlags)});}
        if(entry[4]=="null")entry[4]=doc.add(props);else doc.set(entry[4],props);
    }
    std::uint32_t drawInstanceInput=UINT32_MAX;
    if((rasterizedStreamOutput||captureDrawInstance)&&!appendStreamLink(doc,entry,false,drawInstanceInput))return false;
    doc.set(entryNames[0],entry);

    VertexCapture capture;
    GeometryStreamCapture streamCapture;
    bool capturedStreams=false;
    bool captured=false;
    if(stage==ShaderStage::Vertex&&capturePosition){
        // Only publish capture metadata if the complete actual position
        // capture path is understood for this shader.
        auto captureDoc=doc;
        if(captureVertex(captureDoc,entry,insertion,declaration,capture)){
            doc=std::move(captureDoc);captured=true;
            if(variantFlags)*variantFlags|=QueryVariantCapturesPosition|(indexedCapture?QueryVariantIndexedCapture:0u);
        }
    }else if(stage==ShaderStage::Geometry||domainCapture){
        capturedStreams=domainCapture||captureGeometryStreams(doc,entry,insertion,declaration,streamCapture);
        if(streamOutput){
            if(!capturedStreams||!captureStreamPayload(doc,entry,insertion,declaration,*streamOutput,streamCapture,drawInstanceInput,domainCapture))return false;
            if(rasterizedStreamOutput&&(!captureGeometryRasterPositions(doc,entry,insertion,declaration,streamCapture,false)||
                !(streamCapture.rasterMask&(1u<<streamOutput->rasterizedStream))))return false;
            if(variantFlags)*variantFlags=streamCapture.maxVertices;
        }else if(capturedStreams&&variantFlags){
            *variantFlags|=streamCapture.verticesPerPrimitive<<QueryVariantStreamPrimitiveShift;
            if(geometryCapture&&captureGeometryRasterPositions(doc,entry,insertion,declaration,streamCapture,geometryClip))
                *variantFlags|=(streamCapture.maxVertices<<QueryVariantGeometryMaximumShift)|(streamCapture.rasterMask<<QueryVariantGeometryPositionShift)|
                    (streamCapture.clipCount<<QueryVariantGeometryClipShift);
        }
    }

    // Add the same tool handle annotation emitted by the actual PIX pass,
    // merging with existing struct annotations without touching functions.
    Fields annotations;std::string annotationNode;Fields annotation;
    if(doc.has("!dx.typeAnnotations")&&!doc.get("!dx.typeAnnotations",annotations))return false;
    bool annotated=false;
    for(const auto &ref:annotations){
        Fields row;if(!doc.get(ref,row)||row.empty())return false;
        std::uint32_t tag=0;if(!value32(row[0],tag))return false;
        if(tag==0){
            annotationNode=ref;annotation=row;
            for(const auto &field:row)if(field=="%dx.types.Handle undef")annotated=true;
            break;
        }
    }
    if(!annotated){
        const auto field=doc.add({"i32 6","!\"count\"","i32 3","i32 0","i32 7","i32 4"});
        const auto structure=doc.add({"i32 0",field});
        if(annotation.empty())annotation.push_back("i32 0");
        annotation.push_back("%dx.types.Handle undef");annotation.push_back(structure);
        if(annotationNode.empty()){annotationNode=doc.add(annotation);annotations.insert(annotations.begin(),annotationNode);}
        else doc.set(annotationNode,annotation);
        doc.set("!dx.typeAnnotations",annotations);
    }

    std::string typeText,declText,prolog;
    if(capturedStreams&&!domainCapture){
        for(unsigned i=0;i<4;++i)if(streamCapture.streamMask&(1u<<i))
            prolog+="  %asb.query.so.strip."+std::to_string(i)+" = alloca i32, align 4\n";
        for(unsigned i=0;i<4;++i)if(streamCapture.streamMask&(1u<<i))
            prolog+="  store i32 0, i32* %asb.query.so.strip."+std::to_string(i)+", align 4\n";
        prolog+=streamCapture.rasterAllocations;
    }
    auto addType=[&](std::string_view name,std::string_view body){
        if(original.find(std::string(name)+" = type")==std::string_view::npos)
            typeText+=std::string(name)+" = type "+std::string(body)+"\n";
    };
    auto declare=[&](std::string_view name,std::string_view signature){
        if(original.find(std::string(name)+"(")==std::string_view::npos)
            declText+="declare "+std::string(signature)+"\n";
    };
    addType("%dx.types.Handle","{ i8* }");
    addType("%struct.RWByteAddressBuffer","{ i32 }");
    if(minor>=6){
        addType("%dx.types.ResBind","{ i32, i32, i32, i8 }");
        addType("%dx.types.ResourceProperties","{ i32, i32 }");
        declare("@dx.op.createHandleFromBinding","%dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1)");
        declare("@dx.op.annotateHandle","%dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties)");
        prolog+="  %asb.query.unannotated = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 0, i32 0, i32 -2, i8 1 }, i32 0, i1 false)\n";
        prolog+="  %asb.query.handle = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %asb.query.unannotated, %dx.types.ResourceProperties { i32 4107, i32 0 })\n";
    }else{
        declare("@dx.op.createHandle","%dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1)");
        prolog+="  %asb.query.handle = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 1, i32 "+std::to_string(id)+", i32 0, i1 false)\n";
    }
    if(!logicalMask.empty()){
        if(minor>=6){
            prolog+="  %asb.query.visibility.raw = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 0, i32 0, i32 -14, i8 1 }, i32 0, i1 false)\n";
            prolog+="  %asb.query.visibility = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %asb.query.visibility.raw, %dx.types.ResourceProperties { i32 4107, i32 0 })\n";
        }else prolog+="  %asb.query.visibility = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 1, i32 "+std::to_string(id+1)+", i32 0, i1 false)\n";
        declare("@dx.op.unaryBits.i32","i32 @dx.op.unaryBits.i32(i32, i32)");
    }else if(rasterizedStreamOutput){
        if(minor>=6){
            prolog+="  %asb.query.so.raw = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 1, i32 1, i32 -2, i8 1 }, i32 1, i1 false)\n"
                "  %asb.query.so.handle = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %asb.query.so.raw, %dx.types.ResourceProperties { i32 4107, i32 0 })\n";
        }else prolog+="  %asb.query.so.handle = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 1, i32 "+std::to_string(id+1)+", i32 1, i1 false)\n";
    }
    declare("@dx.op.atomicBinOp.i32","i32 @dx.op.atomicBinOp.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32)");
    if(streamCapture.rasterMask||streamCapture.payload){
        if(streamCapture.payload){
            if(domainCapture)declare("@dx.op.storeOutput.i32","void @dx.op.storeOutput.i32(i32, i32, i32, i8, i32)");
            else declare("@dx.op.primitiveID.i32","i32 @dx.op.primitiveID.i32(i32)");
            if(streamCapture.instances>1)declare("@dx.op.gsInstanceID.i32","i32 @dx.op.gsInstanceID.i32(i32)");
            if(drawInstanceInput!=UINT32_MAX)declare("@dx.op.loadInput.i32","i32 @dx.op.loadInput.i32(i32, i32, i32, i8, i32)");
        }
        addType("%dx.types.ResRet.i32","{ i32, i32, i32, i32, i32 }");
        declare("@dx.op.bufferLoad.i32","%dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32, %dx.types.Handle, i32, i32)");
        declare("@dx.op.bufferStore.i32","void @dx.op.bufferStore.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i8)");
        if(!domainCapture)prolog+=streamCapture.rasterHeader;
    }
    // Two real 32-bit GPU atomics form a 64-bit invocation counter even
    // for SM 6.0. The second adds only carry from wraparound. Resolve is
    // ordered after all GPU shader invocations have finished.
    auto addCounter=[](std::string &text,const std::string &stem,std::uint32_t field,const std::string &increment,
        const std::string &handle="%asb.query.handle"){
        const auto offset=field*8;
        text+="  "+stem+".low = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle "+handle+", i32 0, i32 "+
            std::to_string(offset)+", i32 undef, i32 undef, i32 "+increment+")\n";
        if(increment=="1")text+="  "+stem+".wrap = icmp eq i32 "+stem+".low, -1\n";
        else{
            text+="  "+stem+".sum = add i32 "+stem+".low, "+increment+"\n";
            text+="  "+stem+".wrap = icmp ult i32 "+stem+".sum, "+stem+".low\n";
        }
        text+="  "+stem+".carry = zext i1 "+stem+".wrap to i32\n";
        text+="  "+stem+".high = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle "+handle+", i32 0, i32 "+
            std::to_string(offset+4)+", i32 undef, i32 undef, i32 "+stem+".carry)\n";
    };
    std::string counter,increment="1";
    if(stage==ShaderStage::Mesh){
        declare("@dx.op.flattenedThreadIdInGroup.i32","i32 @dx.op.flattenedThreadIdInGroup.i32(i32)");
        prolog+="  %asb.query.groupIndex = call i32 @dx.op.flattenedThreadIdInGroup.i32(i32 96)\n";
        prolog+="  %asb.query.groupLeader = icmp eq i32 %asb.query.groupIndex, 0\n";
    }
    if(afterCoverage){
        counter+="  %asb.query.covered = xor i1 "+coverageDiscard+", true\n";
        counter+="  %asb.query.increment = zext i1 %asb.query.covered to i32\n";
        increment="%asb.query.increment";
    }
    addCounter(counter,"%asb.query",stageInfo[stageIndex].counter,increment);
    if(!logicalMask.empty()&&!lateVisibility){
        counter+="  %asb.query.logical.covered = select i1 %asb.query.covered, i32 "+std::string(logicalMask)+", i32 0\n";
        counter+="  %asb.query.logical.count = call i32 @dx.op.unaryBits.i32(i32 31, i32 %asb.query.logical.covered)\n";
        addCounter(counter,"%asb.query.logical",0,"%asb.query.logical.count","%asb.query.visibility");
    }
    if(!afterCoverage)prolog+=counter;
    if(domainCapture)prolog+=streamCapture.rasterHeader;
    std::map<std::size_t,std::string> meshCounters;
    std::uint32_t meshCullId=UINT32_MAX;
    if(stage==ShaderStage::Mesh){
        if(variantFlags)*variantFlags|=QueryVariantMeshPrimitiveCounts;
        Fields signatures,primitives;
        if(entry[2]!="null"){
            if(!doc.get(entry[2],signatures)||signatures.size()!=3)return false;
            if(signatures[2]!="null"&&!doc.get(signatures[2],primitives))return false;
            for(const auto &ref:primitives){
                Fields row;std::uint32_t semantic=0;
                if(!doc.get(ref,row)||row.size()!=11||!value8(row[3],semantic))return false;
                if(semantic==30){
                    std::uint32_t rows=0,columns=0;
                    if(meshCullId!=UINT32_MAX||!value32(row[0],meshCullId)||meshCullId==UINT32_MAX||
                        !value32(row[6],rows)||rows!=1||!value8(row[7],columns)||columns!=1)return false;
                }
            }
        }
        if(meshCullId==UINT32_MAX&&variantFlags)*variantFlags|=QueryVariantMeshNoCull;
        constexpr std::string_view intrinsic="@dx.op.setMeshOutputCounts(";
        for(std::size_t i=insertion;i<declaration;++i){
            const auto line=trim(doc.lines[i]);
            if(line=="}")break;
            const auto call=line.find(intrinsic);
            if(call==std::string_view::npos)continue;
            const auto open=call+intrinsic.size(),close=line.find(')',open);
            Fields args;std::uint32_t opcode=0;
            if(close==std::string_view::npos||!tuple("!{"+std::string(line.substr(open,close-open))+"}",args)||
                args.size()!=3||!value32(args[0],opcode)||opcode!=168||!begins(args[2],"i32 ")||!meshCounters.empty())return false;
            auto &count=meshCounters[i];
            count+="  %asb.query.meshPrimitives = select i1 %asb.query.groupLeader, "+args[2]+", i32 0\n";
            addCounter(count,"%asb.query.mesh",13,"%asb.query.meshPrimitives");
        }
    }
    if(meshCapture&&stage==ShaderStage::Amplification&&variantFlags){
        for(std::size_t i=insertion;i<declaration;++i){
            const auto line=trim(doc.lines[i]);
            if(line=="}")break;
            const auto name=line.find("@dx.op.dispatchMesh.");
            if(name==std::string_view::npos)continue;
            const auto open=line.find('(',name),close=line.rfind(')',line.find(';',open));
            Fields args;std::uint32_t op=0,x=0,y=0,z=0;
            if(open!=std::string_view::npos&&close!=std::string_view::npos&&
                tuple("!{"+std::string(line.substr(open+1,close-open-1))+"}",args)&&args.size()==5&&
                value32(args[0],op)&&op==173&&value32(args[1],x)&&value32(args[2],y)&&value32(args[3],z)&&
                x<65536u&&y<65536u&&z<65536u){
                const auto groups=std::uint64_t(x)*y*z;
                if(groups<=MeshDispatchMaximumGroups)*variantFlags|=QueryVariantAmplificationBound|
                    (static_cast<std::uint32_t>(groups)<<QueryVariantAmplificationCountShift);
            }
            break;
        }
    }
    if(meshCapture&&stage==ShaderStage::Mesh&&variantFlags&&
        (meshCullId==UINT32_MAX||meshCullCapture)){
        const bool capturesCull=meshCullId!=UINT32_MAX;
        const auto primitiveBytes=capturesCull?QueryMeshCullPrimitiveBytes:QueryMeshPrimitiveBytes;
        const auto captureMesh=[&]()->bool{
            Fields signatures,outputs;
            std::uint32_t position=UINT32_MAX;
            if(entry[2]=="null"||!doc.get(entry[2],signatures)||signatures.size()!=3||
                !doc.get(signatures[1],outputs)||meshCounters.size()!=1)return false;
            for(const auto &ref:outputs){
                Fields row;std::uint32_t id=0,kind=0,format=0,rows=0,cols=0;
                if(!doc.get(ref,row)||row.size()!=11||!value32(row[0],id)||!value8(row[2],format)||
                    !value8(row[3],kind)||!value32(row[6],rows)||!value8(row[7],cols))return false;
                if(kind==3){
                    if(position!=UINT32_MAX||format!=9||rows!=1||cols!=4)return false;
                    position=id;
                }
            }
            if(position==UINT32_MAX)return false;
            constexpr std::string_view stem="%asb.query.mesh.capture.";
            const std::string prefix(stem);
            const auto sink=std::to_string(QueryCaptureSinkOffset);
            std::map<std::size_t,std::string> writes;
            unsigned positionMask=0;bool indices=false,counts=false,cullWritten=!capturesCull;
            auto parse=[&](std::string_view line,std::size_t name,Fields &args){
                const auto open=line.find('(',name),close=line.find(')',open);
                return open!=std::string_view::npos&&close!=std::string_view::npos&&
                    tuple("!{"+std::string(line.substr(open+1,close-open-1))+"}",args);
            };
            auto store=[](std::string_view addr,const std::string &x,const std::string &y,const std::string &z,
                const std::string &w,unsigned mask){
                return "  call void @dx.op.bufferStore.i32(i32 69, %dx.types.Handle %asb.query.handle, i32 "+
                    std::string(addr)+", i32 undef, i32 "+x+", i32 "+y+", i32 "+z+", i32 "+w+", i8 "+std::to_string(mask)+")\n";
            };
            for(std::size_t i=insertion;i<declaration;++i){
                const auto line=trim(doc.lines[i]);if(line=="}")break;
                auto name=line.find("@dx.op.storeVertexOutput.");
                if(name!=std::string_view::npos){
                    Fields args;std::uint32_t op=0,id=0,row=0,col=0;
                    if(!parse(line,name,args)||args.size()!=6||!value32(args[0],op)||op!=171||!value32(args[1],id))return false;
                    if(id!=position)continue;
                    if(!begins(line.substr(name),"@dx.op.storeVertexOutput.f32(")||
                        !value32(args[2],row)||row||!value8(args[3],col)||col>=4||
                        !begins(args[4],"float ")||!begins(args[5],"i32 "))return false;
                    positionMask|=1u<<col;
                    const auto s=prefix+std::to_string(i);
                    auto &out=writes[i];
                    out+="  "+s+".validIndex = icmp ult "+args[5]+", "+prefix+"vertexLimit\n";
                    out+="  "+s+".valid = and i1 "+prefix+"slotValid, "+s+".validIndex\n";
                    out+="  "+s+".offset = mul "+args[5]+", "+std::to_string(QueryMeshVertexBytes)+"\n";
                    out+="  "+s+".base = add i32 "+s+".offset, "+prefix+"vertexBase\n";
                    out+="  "+s+".component = add i32 "+s+".base, "+std::to_string(col*4)+"\n";
                    out+="  "+s+".address = select i1 "+s+".valid, i32 "+s+".component, i32 "+sink+"\n";
                    out+="  "+s+".bits = bitcast "+args[4]+" to i32\n";
                    out+=store(s+".address",s+".bits","undef","undef","undef",1);
                    continue;
                }
                name=line.find("@dx.op.storePrimitiveOutput.");
                if(capturesCull&&name!=std::string_view::npos){
                    Fields args;std::uint32_t op=0,id=0,row=0,col=0;
                    if(!parse(line,name,args)||args.size()!=6||!value32(args[0],op)||op!=172||
                        !value32(args[1],id))return false;
                    if(id!=meshCullId)continue;
                    if(!begins(line.substr(name),"@dx.op.storePrimitiveOutput.i32(")||
                        !value32(args[2],row)||row||!value8(args[3],col)||col||
                        !begins(args[4],"i32 ")||!begins(args[5],"i32 "))return false;
                    const auto s=prefix+std::to_string(i);
                    auto &out=writes[i];
                    out+="  "+s+".validIndex = icmp ult "+args[5]+", "+prefix+"primitiveLimit\n";
                    out+="  "+s+".valid = and i1 "+prefix+"slotValid, "+s+".validIndex\n";
                    out+="  "+s+".offset = mul "+args[5]+", "+std::to_string(primitiveBytes)+"\n";
                    out+="  "+s+".record = add i32 "+s+".offset, "+prefix+"primitiveBase\n";
                    out+="  "+s+".cull = add i32 "+s+".record, "+std::to_string(QueryMeshPrimitiveBytes)+"\n";
                    out+="  "+s+".address = select i1 "+s+".valid, i32 "+s+".cull, i32 "+sink+"\n";
                    out+=store(s+".address",args[4].substr(4),"undef","undef","undef",1);
                    cullWritten=true;continue;
                }
                name=line.find("@dx.op.emitIndices(");
                if(name!=std::string_view::npos){
                    Fields args;std::uint32_t op=0;
                    if(!parse(line,name,args)||args.size()!=5||!value32(args[0],op)||op!=169||
                        !begins(args[1],"i32 ")||!begins(args[2],"i32 ")||!begins(args[3],"i32 ")||!begins(args[4],"i32 "))return false;
                    const auto s=prefix+std::to_string(i);
                    auto &out=writes[i];
                    out+="  "+s+".validIndex = icmp ult "+args[1]+", "+prefix+"primitiveLimit\n";
                    out+="  "+s+".valid = and i1 "+prefix+"slotValid, "+s+".validIndex\n";
                    out+="  "+s+".offset = mul "+args[1]+", "+std::to_string(primitiveBytes)+"\n";
                    out+="  "+s+".record = add i32 "+s+".offset, "+prefix+"primitiveBase\n";
                    out+="  "+s+".address = select i1 "+s+".valid, i32 "+s+".record, i32 "+sink+"\n";
                    out+=store(s+".address",args[2].substr(4),args[3].substr(4),args[4].substr(4),"undef",7);
                    indices=true;continue;
                }
                name=line.find("@dx.op.setMeshOutputCounts(");
                if(name!=std::string_view::npos){
                    Fields args;std::uint32_t op=0;
                    if(!parse(line,name,args)||args.size()!=3||!value32(args[0],op)||op!=168||
                        !begins(args[1],"i32 ")||!begins(args[2],"i32 ")||counts)return false;
                    const auto s=prefix+std::to_string(i);auto &out=writes[i];
                    out+="  "+s+".validVertices = icmp ule "+args[1]+", "+prefix+"vertexLimit\n";
                    out+="  "+s+".validPrimitives = icmp ule "+args[2]+", "+prefix+"primitiveLimit\n";
                    out+="  "+s+".validCounts = and i1 "+s+".validVertices, "+s+".validPrimitives\n";
                    out+="  "+s+".vertices = select i1 "+s+".validCounts, "+args[1]+", i32 0\n";
                    out+="  "+s+".primitives = select i1 "+s+".validCounts, "+args[2]+", i32 0\n";
                    out+=store(prefix+"headerWrite",s+".vertices",s+".primitives","0","0",15);
                    counts=true;
                }
            }
            if(positionMask!=15||!indices||!counts||!cullWritten)return false;
            addType("%dx.types.ResRet.i32","{ i32, i32, i32, i32, i32 }");
            declare("@dx.op.bufferLoad.i32","%dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32, %dx.types.Handle, i32, i32)");
            declare("@dx.op.bufferStore.i32","void @dx.op.bufferStore.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i8)");
            declare("@dx.op.barrier","void @dx.op.barrier(i32, i32)");
            typeText+="@asb.query.mesh.slots = internal addrspace(3) global [128 x i32] undef, align 4\n";
            prolog+="  "+prefix+"header = call %dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32 68, %dx.types.Handle %asb.query.handle, i32 "+
                std::to_string(QueryCaptureHeaderOffset)+", i32 undef)\n";
            prolog+=R"ir(  %asb.query.mesh.capture.capacity = extractvalue %dx.types.ResRet.i32 %asb.query.mesh.capture.header, 1
  %asb.query.mesh.capture.vertexLimit = extractvalue %dx.types.ResRet.i32 %asb.query.mesh.capture.header, 2
  %asb.query.mesh.capture.primitiveLimit = extractvalue %dx.types.ResRet.i32 %asb.query.mesh.capture.header, 3
  %asb.query.mesh.capture.leader = zext i1 %asb.query.groupLeader to i32
)ir";
            prolog+="  "+prefix+"rawSlot = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle %asb.query.handle, i32 0, i32 "+
                std::to_string(QueryCaptureHeaderOffset)+", i32 undef, i32 undef, i32 "+prefix+"leader)\n";
            prolog+=R"ir(  %asb.query.mesh.capture.slotPointer = getelementptr inbounds [128 x i32], [128 x i32] addrspace(3)* @asb.query.mesh.slots, i32 0, i32 %asb.query.groupIndex
  store i32 %asb.query.mesh.capture.rawSlot, i32 addrspace(3)* %asb.query.mesh.capture.slotPointer, align 4
  call void @dx.op.barrier(i32 80, i32 9)
  %asb.query.mesh.capture.slot = load i32, i32 addrspace(3)* getelementptr inbounds ([128 x i32], [128 x i32] addrspace(3)* @asb.query.mesh.slots, i32 0, i32 0), align 4
  %asb.query.mesh.capture.slotValid = icmp ult i32 %asb.query.mesh.capture.slot, %asb.query.mesh.capture.capacity
  %asb.query.mesh.capture.slotSafe = select i1 %asb.query.mesh.capture.slotValid, i32 %asb.query.mesh.capture.slot, i32 0
)ir";
            prolog+="  "+prefix+"vertexBytes = mul i32 "+prefix+"vertexLimit, "+std::to_string(QueryMeshVertexBytes)+"\n";
            prolog+="  "+prefix+"primitiveBytes = mul i32 "+prefix+"primitiveLimit, "+std::to_string(primitiveBytes)+"\n";
            prolog+="  "+prefix+"payloadBytes = add i32 "+prefix+"vertexBytes, "+prefix+"primitiveBytes\n";
            prolog+="  "+prefix+"strideRaw = add i32 "+prefix+"payloadBytes, "+std::to_string(QueryMeshRecordHeaderBytes+15)+"\n";
            prolog+="  "+prefix+"stride = and i32 "+prefix+"strideRaw, -16\n";
            prolog+="  "+prefix+"slotOffset = mul i32 "+prefix+"slotSafe, "+prefix+"stride\n";
            prolog+="  "+prefix+"recordBase = add i32 "+prefix+"slotOffset, "+std::to_string(QueryCaptureDataOffset)+"\n";
            prolog+="  "+prefix+"vertexBase = add i32 "+prefix+"recordBase, "+std::to_string(QueryMeshRecordHeaderBytes)+"\n";
            prolog+="  "+prefix+"primitiveBase = add i32 "+prefix+"vertexBase, "+prefix+"vertexBytes\n";
            prolog+="  "+prefix+"headerValid = and i1 "+prefix+"slotValid, %asb.query.groupLeader\n";
            prolog+="  "+prefix+"headerWrite = select i1 "+prefix+"headerValid, i32 "+prefix+"recordBase, i32 "+sink+"\n";
            prolog+=store(prefix+"headerWrite","0","0","0","0",15);
            for(auto &write:writes)meshCounters[write.first]+=write.second;
            return true;
        };
        if(captureMesh()){
            *variantFlags|=QueryVariantMeshCapture;
            if(capturesCull)*variantFlags|=QueryVariantMeshCullCapture;
        }
    }
    if(captured){
        addType("%dx.types.ResRet.i32","{ i32, i32, i32, i32, i32 }");
        declare("@dx.op.loadInput.i32","i32 @dx.op.loadInput.i32(i32, i32, i32, i8, i32)");
        declare("@dx.op.bufferLoad.i32","%dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32, %dx.types.Handle, i32, i32)");
        declare("@dx.op.bufferStore.i32","void @dx.op.bufferStore.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i8)");
        prolog+="  %asb.query.vertex = call i32 @dx.op.loadInput.i32(i32 4, i32 "+std::to_string(capture.vertexId)+", i32 0, i8 0, i32 undef)\n";
        prolog+="  %asb.query.instance = call i32 @dx.op.loadInput.i32(i32 4, i32 "+std::to_string(capture.instanceId)+", i32 0, i8 0, i32 undef)\n";
        prolog+="  %asb.query.capture.header = call %dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32 68, %dx.types.Handle %asb.query.handle, i32 "+
            std::to_string(QueryCaptureHeaderOffset)+", i32 undef)\n";
        prolog+="  %asb.query.vertexStart = extractvalue %dx.types.ResRet.i32 %asb.query.capture.header, 0\n";
        prolog+="  %asb.query.vertexCount = extractvalue %dx.types.ResRet.i32 %asb.query.capture.header, 1\n";
        prolog+="  %asb.query.instanceStart = extractvalue %dx.types.ResRet.i32 %asb.query.capture.header, 2\n";
        prolog+="  %asb.query.instanceCount = extractvalue %dx.types.ResRet.i32 %asb.query.capture.header, 3\n";
        if(indexedCapture){
            prolog+="  %asb.query.sparse = icmp eq i32 %asb.query.vertexStart, -1\n";
            prolog+="  %asb.query.linear = sub i32 %asb.query.vertex, %asb.query.vertexStart\n";
            prolog+="  %asb.query.linearValid = icmp ult i32 %asb.query.linear, %asb.query.vertexCount\n";
            prolog+="  %asb.query.captureEntries = mul i32 %asb.query.vertexCount, %asb.query.instanceCount\n";
            prolog+="  %asb.query.captureBytes = shl i32 %asb.query.captureEntries, 4\n";
            prolog+="  %asb.query.lookupBase = add i32 %asb.query.captureBytes, "+std::to_string(QueryCaptureDataOffset)+"\n";
            std::string low="0",high="%asb.query.vertexCount";
            for(unsigned i=0;i<32;++i){
                const auto k="%asb.query.search."+std::to_string(i);
                prolog+="  "+k+".sum = add i32 "+low+", "+high+"\n";
                prolog+="  "+k+".mid = lshr i32 "+k+".sum, 1\n";
                prolog+="  "+k+".open = icmp ult i32 "+low+", "+high+"\n";
                prolog+="  "+k+".active = and i1 "+k+".open, %asb.query.sparse\n";
                prolog+="  "+k+".bytes = shl i32 "+k+".mid, 2\n";
                prolog+="  "+k+".raw = add i32 "+k+".bytes, %asb.query.lookupBase\n";
                prolog+="  "+k+".address = select i1 "+k+".active, i32 "+k+".raw, i32 "+std::to_string(QueryCaptureHeaderOffset)+"\n";
                prolog+="  "+k+".loaded = call %dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32 68, %dx.types.Handle %asb.query.handle, i32 "+k+".address, i32 undef)\n";
                prolog+="  "+k+".key = extractvalue %dx.types.ResRet.i32 "+k+".loaded, 0\n";
                prolog+="  "+k+".less = icmp ult i32 "+k+".key, %asb.query.vertex\n";
                prolog+="  "+k+".right = and i1 "+k+".active, "+k+".less\n";
                prolog+="  "+k+".next = add i32 "+k+".mid, 1\n";
                prolog+="  "+k+".low = select i1 "+k+".right, i32 "+k+".next, i32 "+low+"\n";
                prolog+="  "+k+".notLess = xor i1 "+k+".less, true\n";
                prolog+="  "+k+".left = and i1 "+k+".active, "+k+".notLess\n";
                prolog+="  "+k+".high = select i1 "+k+".left, i32 "+k+".mid, i32 "+high+"\n";
                low=k+".low";high=k+".high";
            }
            prolog+="  %asb.query.lookupInRange = icmp ult i32 "+low+", %asb.query.vertexCount\n";
            prolog+="  %asb.query.lookupActive = and i1 %asb.query.lookupInRange, %asb.query.sparse\n";
            prolog+="  %asb.query.lookupBytes = shl i32 "+low+", 2\n";
            prolog+="  %asb.query.lookupRaw = add i32 %asb.query.lookupBase, %asb.query.lookupBytes\n";
            prolog+="  %asb.query.lookupAddress = select i1 %asb.query.lookupActive, i32 %asb.query.lookupRaw, i32 "+std::to_string(QueryCaptureHeaderOffset)+"\n";
            prolog+="  %asb.query.lookupValue = call %dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32 68, %dx.types.Handle %asb.query.handle, i32 %asb.query.lookupAddress, i32 undef)\n";
            prolog+="  %asb.query.lookupKey = extractvalue %dx.types.ResRet.i32 %asb.query.lookupValue, 0\n";
            prolog+="  %asb.query.lookupMatch = icmp eq i32 %asb.query.lookupKey, %asb.query.vertex\n";
            prolog+="  %asb.query.lookupValid = and i1 %asb.query.lookupActive, %asb.query.lookupMatch\n";
            prolog+="  %asb.query.vertexLocal = select i1 %asb.query.sparse, i32 "+low+", i32 %asb.query.linear\n";
            prolog+="  %asb.query.vertexValid = select i1 %asb.query.sparse, i1 %asb.query.lookupValid, i1 %asb.query.linearValid\n";
        }else{
            prolog+="  %asb.query.vertexLocal = sub i32 %asb.query.vertex, %asb.query.vertexStart\n";
            prolog+="  %asb.query.vertexValid = icmp ult i32 %asb.query.vertexLocal, %asb.query.vertexCount\n";
        }
        prolog+="  %asb.query.instanceLocal = sub i32 %asb.query.instance, %asb.query.instanceStart\n";
        prolog+="  %asb.query.instanceValid = icmp ult i32 %asb.query.instanceLocal, %asb.query.instanceCount\n";
        prolog+="  %asb.query.valid = and i1 %asb.query.vertexValid, %asb.query.instanceValid\n";
        prolog+="  %asb.query.instanceOffset = mul i32 %asb.query.instanceLocal, %asb.query.vertexCount\n";
        prolog+="  %asb.query.element = add i32 %asb.query.instanceOffset, %asb.query.vertexLocal\n";
        prolog+="  %asb.query.positionBytes = mul i32 %asb.query.element, 16\n";
        prolog+="  %asb.query.positionOffset = add i32 %asb.query.positionBytes, "+std::to_string(QueryCaptureDataOffset)+"\n";
        prolog+="  %asb.query.capture.offset = select i1 %asb.query.valid, i32 %asb.query.positionOffset, i32 "+
            std::to_string(QueryCaptureSinkOffset)+"\n";
    }
    bool logicalEntry=false;
    unsigned logicalReturns=0;
    for(std::size_t i=0;i<doc.lines.size();++i){
        if(i==types)instrumented+=typeText;
        if(i==insertion)instrumented+=prolog;
        if(i==declaration)instrumented+=declText;
        // A companion external root signature owns the additional tool
        // UAV. The uninstrumented app container is never modified.
        const auto code=trim(doc.lines[i]);
        if(begins(code,"!dx.rootSignature = "))continue;
        if(lateVisibility){
            if(begins(code,"define "))logicalEntry=code.find(symbol+"(")!=std::string_view::npos;
            else if(code=="}")logicalEntry=false;
            else if(logicalEntry&&begins(code,"ret void")){
                const auto stem="%asb.query.logical."+std::to_string(logicalReturns++);
                instrumented+="  "+stem+".mask = load i32, i32* "+std::string(logicalVisibleSlot)+", align 4\n";
                instrumented+="  "+stem+".alive = load i32, i32* "+std::string(logicalAliveSlot)+", align 4\n";
                instrumented+="  "+stem+".valid = icmp ne i32 "+stem+".alive, 0\n";
                instrumented+="  "+stem+".covered = select i1 "+stem+".valid, i32 "+stem+".mask, i32 0\n";
                instrumented+="  "+stem+".count = call i32 @dx.op.unaryBits.i32(i32 31, i32 "+stem+".covered)\n";
                addCounter(instrumented,stem,0,stem+".count","%asb.query.visibility");
            }
        }
        instrumented+=doc.lines[i];instrumented+='\n';
        if(afterCoverage&&i==coverageSite)instrumented+=counter;
        if(const auto mesh=meshCounters.find(i);mesh!=meshCounters.end())instrumented+=mesh->second;
        if(captured){const auto store=capture.stores.find(i);if(store!=capture.stores.end())instrumented+=store->second;}
        if(capturedStreams){const auto operation=streamCapture.operations.find(i);
            if(operation!=streamCapture.operations.end())instrumented+=operation->second;}
    }
    return !instrumented.empty()&&(!lateVisibility||logicalReturns!=0);
}
// Direct3D raw views apply bounds independently to each component of a
// multi-component load/store. The ARM64 converter's genuine bounds option
// checks the starting byte of a vector operation; split only known raw
// accesses before handing the variant to that unchanged converter.
// Microsoft DXIL token definitions: createHandle 57, bufferLoad/Store
// 68/69, rawBufferLoad/Store 139/140, annotateHandle 216. ResourceKind 11
// is RawBuffer (DxilConstants.h / DxilResourceProperties.h).
namespace {
bool rawFloatingBits(std::string_view source,std::uint64_t &bits)
{
    const auto end=source.data()+source.size();
    if(begins(source,"0x")){
        const auto parsed=std::from_chars(source.data()+2,end,bits,16);
        return parsed.ec==std::errc()&&parsed.ptr==end;
    }
    double value=0;
    const auto parsed=std::from_chars(source.data(),end,value);
    if(parsed.ec!=std::errc()||parsed.ptr!=end)return false;
    std::memcpy(&bits,&value,sizeof(bits));
    return true;
}

struct RawCall {
    std::string result, type, name, suffix;
    Fields args;
};

std::string_view rawCode(std::string_view line)
{
    const auto comment=line.find(';');
    return trim(line.substr(0,comment));
}
bool rawBlockLabel(std::string_view line,std::string &block)
{
    const auto code=rawCode(line);
    if(!code.empty()&&code.back()==':'){
        block="%"+std::string(trim(code.substr(0,code.size()-1)));
        return true;
    }
    const auto label=trim(line);
    if(!begins(label,"; <label>:"))return false;
    const auto id=label.substr(10);
    const auto digits=id.substr(0,id.find_first_not_of("0123456789"));
    if(digits.empty())return false;
    block="%"+std::string(digits);
    return true;
}
bool rawCall(std::string_view text,RawCall &out,bool library=false)
{
    text=rawCode(text);
    auto at=text.find("@dx.op.");
    if(library&&at==std::string_view::npos)at=text.find("@\"dx.op.");
    if(at==std::string_view::npos)return false;
    auto lead=trim(text.substr(0,at));
    const auto eq=lead.find(" = ");
    out={};
    if(eq!=std::string_view::npos){
        out.result=std::string(trim(lead.substr(0,eq)));
        lead=trim(lead.substr(eq+3));
        if(out.result.empty()||out.result.front()!='%')return false;
    }
    if(begins(lead,"tail "))lead=trim(lead.substr(5));
    if(!begins(lead,"call "))return false;
    out.type=std::string(trim(lead.substr(5)));
    const auto open=text.find('(',at),close=text.rfind(')');
    if(open==std::string_view::npos||close==std::string_view::npos||close<=open)return false;
    out.name=std::string(trim(text.substr(at,open-at)));
    out.suffix=std::string(text.substr(close+1));
    return tuple("!{"+std::string(text.substr(open+1,close-open-1))+"}",out.args);
}

std::string rawRender(const RawCall &c,const Fields &args,std::string_view result,bool preserveSuffix)
{
    std::string line="  ";
    if(!result.empty())line+=std::string(result)+" = ";
    line+="call "+c.type+" "+c.name+"(";
    for(std::size_t n=0;n<args.size();++n){if(n)line+=", ";line+=args[n];}
    line+=")";
    if(preserveSuffix)line+=c.suffix;
    return line+"\n";
}

bool rawIdentifierChar(char c)
{
    return (c>='0'&&c<='9')||(c>='A'&&c<='Z')||(c>='a'&&c<='z')||
        c=='_'||c=='.'||c=='$'||c=='-';
}
template<class Consumer>
void rawReferences(std::string_view line,Consumer consume)
{
    line=rawCode(line);
    for(std::size_t at=0;(at=line.find('%',at))!=std::string_view::npos;){
        std::size_t end=at+1;
        if(end<line.size()&&line[end]=='"'){
            ++end;bool escaped=false;
            for(;end<line.size();++end){
                if(escaped){escaped=false;continue;}
                if(line[end]=='\\'){escaped=true;continue;}
                if(line[end]=='"'){++end;break;}
            }
        }else while(end<line.size()&&rawIdentifierChar(line[end]))++end;
        if(end>at+1)consume(line.substr(at,end-at));
        at=end;
    }
}
bool rawExtract(std::string_view line,const RawCall &c,std::string &result,unsigned &lane)
{
    line=rawCode(line);const auto eq=line.find(" = ");
    if(eq==std::string_view::npos)return false;
    const auto prefix="extractvalue "+c.type+" "+c.result+", ";
    const auto rhs=trim(line.substr(eq+3));
    if(!begins(rhs,prefix))return false;
    auto tail=trim(rhs.substr(prefix.size()));
    const auto end=tail.find(',');
    std::uint32_t value=0;
    if(!number(trim(tail.substr(0,end)),value)||value>4)return false;
    result=std::string(trim(line.substr(0,eq)));lane=value;
    return !result.empty()&&result.front()=='%';
}

enum class BufferAddressKind { Raw, Structured };
std::map<std::uint64_t,BufferAddressKind> bufferRanges(const ModuleText &doc)
{
    std::map<std::uint64_t,BufferAddressKind> result;Fields resourcesName,resources;
    if(!doc.get("!dx.resources",resourcesName)||resourcesName.size()!=1||
       !doc.get(resourcesName[0],resources)||resources.size()<2)return result;
    for(unsigned cls=0;cls<2;++cls){
        Fields entries;if(!doc.get(resources[cls],entries))continue;
        for(const auto &entry:entries){
            Fields fields;std::uint32_t id=0,kind=0;
            if(doc.get(entry,fields)&&fields.size()>6&&value32(fields[0],id)&&
               value32(fields[6],kind)&&(kind==11||kind==12))
                result.emplace((std::uint64_t(cls)<<32)|id,kind==11?BufferAddressKind::Raw:BufferAddressKind::Structured);
        }
    }
    return result;
}

bool resourceRangeType(std::string &value,std::uint32_t count)
{
    const auto type=trim(value);
    if(count<=1||begins(type,"["))return true;
    constexpr std::string_view suffix="* undef";
    if(type.size()<=suffix.size()||type.substr(type.size()-suffix.size())!=suffix)return false;
    auto pointer=type.size()-suffix.size();
    const auto addressSpace=type.rfind(" addrspace(",pointer);
    if(addressSpace!=std::string_view::npos&&type[pointer-1]==')')pointer=addressSpace;
    const auto element=trim(type.substr(0,pointer));
    if(element.empty())return false;
    value="["+std::to_string(count==UINT32_MAX?0:count)+" x "+std::string(element)+"]"+std::string(type.substr(pointer));
    return true;
}

bool removeUnusedDxilDeclarations(ModuleText &doc)
{
    for(auto &line:doc.lines){
        const auto code=rawCode(line);
        if(!begins(code,"declare "))continue;
        const auto at=code.find("@dx.op.");
        if(at==std::string_view::npos)continue;
        const auto open=code.find('(',at);if(open==std::string_view::npos)return false;
        const auto symbol=std::string(code.substr(at,open-at))+"(";
        const auto used=std::any_of(doc.lines.begin(),doc.lines.end(),[&](const auto &other){
            return &other!=&line&&rawCode(other).find(symbol)!=std::string_view::npos;
        });
        if(!used)line.clear();
    }
    return true;
}

bool normalizeLegacyModule(ModuleText &doc)
{
    Fields modelName,model,versionName,version,resourceName,resources,entries,entry;
    std::uint32_t major=0,minor=0;
    if(!doc.get("!dx.shaderModel",modelName)||modelName.size()!=1||!doc.get(modelName[0],model)||model.size()!=3||
        !value32(model[1],major)||major!=6||!value32(model[2],minor)||minor!=0||
        !doc.get("!dx.valver",versionName)||versionName.size()!=1||!doc.get(versionName[0],version)||version.size()!=2||
        !value32(version[0],major)||major!=1||!value32(version[1],minor)||minor>=6||
        !doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entries[0],entry)||entry.size()!=5)return false;
    if(doc.has("!dx.resources")&&(!doc.get("!dx.resources",resourceName)||resourceName.size()!=1||
        !doc.get(resourceName[0],resources)||resources.size()<2))return false;
    bool rawOrStructured=false;
    std::size_t uavRanges=0;
    for(unsigned cls=0;cls<std::min<std::size_t>(4,resources.size());++cls){
        if(resources[cls]=="null")continue;
        Fields ranges;if(!doc.get(resources[cls],ranges))return false;
        if(cls==1)uavRanges=ranges.size();
        for(const auto &r:ranges){
            Fields row;std::uint32_t count=0;
            if(!doc.get(r,row)||row.size()<6||!value32(row[5],count)||!count)return false;
            if(cls<2){
                std::uint32_t kind=0;if(row.size()<=6||!value32(row[6],kind))return false;
                rawOrStructured|=kind==11||kind==12;
            }
            const auto previous=row[1];
            if(!resourceRangeType(row[1],count))return false;
            if(row[1]!=previous)doc.set(r,row);
        }
    }
    constexpr std::uint64_t resourceMask=(1ull<<4)|(1ull<<15)|(1ull<<16);
    const std::uint64_t resourceFlags=(rawOrStructured?1ull<<4:0)|(uavRanges>8?1ull<<15:0)|
        (uavRanges&&model[0]!="!\"cs\""&&model[0]!="!\"ps\""?1ull<<16:0);
    Fields props;if(entry[4]!="null"&&!doc.get(entry[4],props))return false;
    if(props.size()%2)return false;
    bool haveFlags=false;
    for(std::size_t i=0;i<props.size();i+=2){
        std::uint32_t tag=0;if(!value32(props[i],tag))return false;
        if(tag!=0)continue;
        std::uint64_t flags=0;if(haveFlags||!value64(props[i+1],flags))return false;
        props[i+1]="i64 "+std::to_string((flags&~resourceMask)|resourceFlags);haveFlags=true;
    }
    if(!haveFlags&&resourceFlags)props.insert(props.begin(),{"i32 0","i64 "+std::to_string(resourceFlags)});
    if(!props.empty()){
        if(entry[4]=="null"){entry[4]=doc.add(props);doc.set(entries[0],entry);}
        else doc.set(entry[4],props);
    }
    return removeUnusedDxilDeclarations(doc);
}

bool bufferHandleDeclaration(const RawCall &c,const std::map<std::uint64_t,BufferAddressKind> &ranges,BufferAddressKind &kind)
{
    if(c.result.empty()||c.type!="%dx.types.Handle")return false;
    std::uint32_t opcode=0;if(c.args.empty()||!value32(c.args[0],opcode))return false;
    if(c.name=="@dx.op.createHandle"&&opcode==57&&c.args.size()==5){
        std::uint32_t cls=0,range=0;
        if(!value8(c.args[1],cls)||cls>=2||!value32(c.args[2],range))return false;
        const auto found=ranges.find((std::uint64_t(cls)<<32)|range);
        if(found==ranges.end())return false;
        kind=found->second;return true;
    }
    if(c.name=="@dx.op.annotateHandle"&&opcode==216&&c.args.size()==3){
        // The resource's kind is the low byte of the first properties word.
        constexpr std::string_view prefix="%dx.types.ResourceProperties ";
        if(!begins(c.args[2],prefix))return false;
        Fields props;std::uint32_t word=0;
        if(!tuple("!"+std::string(trim(std::string_view(c.args[2]).substr(prefix.size()))),props)||
            props.size()!=2||!value32(props[0],word)||((word&255)!=11&&(word&255)!=12))return false;
        kind=(word&255)==11?BufferAddressKind::Raw:BufferAddressKind::Structured;return true;
    }
    return false;
}

struct RawOperation {
    bool store=false,extended=false;
    unsigned width=0,mask=0,alignment=0,addressArgument=2;
    std::string scalar;
};
bool describeRawOperation(const RawCall &c,const std::map<std::string,BufferAddressKind,std::less<>> &handles,RawOperation &op)
{
    if(c.args.size()<4)return false;
    constexpr std::string_view handleType="%dx.types.Handle ";
    if(!begins(c.args[1],handleType))return false;
    const auto handle=handles.find(trim(std::string_view(c.args[1]).substr(handleType.size())));
    if(handle==handles.end())return false;
    if(handle->second==BufferAddressKind::Structured){
        op.addressArgument=3;
        std::uint32_t offset=0;
        if(!value32(c.args[3],offset))return false;
    }else if(c.args[3]!="i32 undef")return false;
    std::uint32_t opcode=0;if(!value32(c.args[0],opcode))return false;
    const std::string_view name=c.name;
    if(begins(name,"@dx.op.bufferStore.")&&opcode==69&&c.args.size()==9){op.store=true;}
    else if(begins(name,"@dx.op.rawBufferStore.")&&opcode==140&&c.args.size()==10){op.store=true;op.extended=true;}
    else if(begins(name,"@dx.op.bufferLoad.")&&opcode==68&&c.args.size()==4){}
    else if(begins(name,"@dx.op.rawBufferLoad.")&&opcode==139&&c.args.size()==6){op.extended=true;}
    else return false;
    if(op.store!=(c.type=="void")||(!op.store&&c.result.empty()))return false;
    const auto suffix=name.substr(name.rfind('.')+1);
    if(suffix=="i16"){op.width=2;op.scalar="i16";}
    else if(suffix=="i32"){op.width=4;op.scalar="i32";}
    else if(suffix=="i64"){op.width=8;op.scalar="i64";}
    else if(suffix=="f16"){op.width=2;op.scalar="half";}
    else if(suffix=="f32"){op.width=4;op.scalar="float";}
    else if(suffix=="f64"){op.width=8;op.scalar="double";}
    else return false;
    if(!op.extended&&op.width!=4)return false;
    op.mask=15;
    if((op.store||op.extended)&&!value8(c.args[op.store?8:4],op.mask))return false;
    if(op.mask!=1&&op.mask!=3&&op.mask!=7&&op.mask!=15)return false;
    if(op.extended&&(!value32(c.args.back(),op.alignment)||!op.alignment||
        (op.alignment&(op.alignment-1))))return false;
    if(!begins(c.args[op.addressArgument],"i32 "))return false;
    auto addr=trim(std::string_view(c.args[op.addressArgument]).substr(4));
    std::uint32_t constant=0;
    if(op.addressArgument==3&&value32(c.args[3],constant)&&constant>UINT32_MAX-3*op.width)return false;
    return (!addr.empty()&&addr.front()=='%')||value32(c.args[op.addressArgument],constant);
}

Fields rawScalarArgs(const RawCall &c,const RawOperation &op,unsigned lane,std::string_view address)
{
    auto a=c.args;a[op.addressArgument]="i32 "+std::string(address);
    if(op.store){
        a[4]=c.args[4+lane];
        for(unsigned i=5;i<=7;++i)a[i]=op.scalar+" undef";
        a[8]="i8 1";
    }else if(op.extended)a[4]="i8 1";
    if(op.extended&&lane){
        // A lane offset can reduce the original alignment guarantee.
        auto alignment=op.alignment;const unsigned delta=lane*op.width;
        while(delta&(alignment-1))alignment>>=1;
        a.back()="i32 "+std::to_string(alignment);
    }
    return a;
}

void rawEmitLane(const RawCall &c,const RawOperation &op,unsigned lane,const std::string &stem,
    std::string &text,std::string &value)
{
    const auto base=std::string(trim(std::string_view(c.args[op.addressArgument]).substr(4)));
    const unsigned delta=lane*op.width;
    const auto address="%"+stem+".offset",result="%"+stem+".load",loaded="%"+stem+".value";
    std::uint32_t constant=0;
    const bool immediate=value32(c.args[op.addressArgument],constant);
    if(!immediate)
        text+="  "+address+" = add i32 "+base+", "+std::to_string(delta)+"\n";
    const auto offset=immediate?std::to_string(static_cast<std::uint32_t>(constant+delta)):address;
    text+=rawRender(c,rawScalarArgs(c,op,lane,offset),op.store?std::string_view{}:std::string_view(result),false);
    if(!op.store){
        text+="  "+loaded+" = extractvalue "+c.type+" "+result+", 0\n";
        value=loaded;
    }
}
} // namespace

template<class Emit,class Load>
static std::string aliasedLineMiss(Emit emit,Load load,std::uint32_t position,std::uint32_t endpoints)
{
    const auto op=[&](const char *instruction,const std::string &a,const std::string &b){
        return emit(std::string(instruction)+" "+a+", "+b);
    };
    const auto select=[&](const char *type,const std::string &condition,const std::string &a,const std::string &b){
        return emit("select i1 "+condition+", "+type+" "+a+", "+type+" "+b);
    };
    std::string valid="true";
    const auto fixed=[&](const std::string &value){
        const auto inRange=op("and i1",op("fcmp oge float",value,"-1.048576e+06"),op("fcmp ole float",value,"1.048576e+06"));
        valid=op("and i1",valid,inRange);
        const auto scaled=op("fmul float",select("float",inRange,value,"0.000000e+00"),"2.560000e+02");
        const auto rounded=emit("call float @dx.op.unary.f32(i32 26, float "+scaled+")");
        return emit("sext i32 "+emit("fptosi float "+rounded+" to i32")+" to i64");
    };
    const auto x=fixed(load(position,0)),y=fixed(load(position,1));
    const auto ax=op("sub i64",fixed(load(endpoints,0)),x),ay=op("sub i64",fixed(load(endpoints,1)),y);
    const auto bx=op("sub i64",fixed(load(endpoints,2)),x),by=op("sub i64",fixed(load(endpoints,3)),y);
    const auto dx=op("sub i64",bx,ax),dy=op("sub i64",by,ay);
    const auto abs=[&](const std::string &value){
        return select("i64",op("icmp slt i64",value,"0"),op("sub i64","0",value),value);
    };
    const auto yMajor=op("icmp sgt i64",abs(dy),abs(dx));
    const auto au=op("add i64",ax,ay),av=op("sub i64",ax,ay);
    const auto bu=op("add i64",bx,by),bv=op("sub i64",bx,by);
    const auto du=op("sub i64",bu,au),dv=op("sub i64",bv,av);
    struct Fraction {std::string n,d;};
    Fraction enter{"0","1"},exit{"1","1"};
    const auto compare=[&](const char *predicate,const Fraction &a,const Fraction &b){
        return op(predicate,op("mul i64",a.n,b.d),op("mul i64",b.n,a.d));
    };
    const auto restrictToAxis=[&](const std::string &origin,const std::string &delta,bool openLow){
        const auto parallel=op("icmp eq i64",delta,"0");
        const auto reversed=op("icmp slt i64",delta,"0");
        const auto parallelInside=op("and i1",op(openLow?"icmp sgt i64":"icmp sge i64",origin,"-128"),
            op(openLow?"icmp sle i64":"icmp slt i64",origin,"128"));
        valid=op("and i1",valid,select("i1",parallel,parallelInside,"true"));
        const auto denominator=abs(delta);
        const Fraction first{select("i64",reversed,op("sub i64",origin,"128"),op("sub i64","-128",origin)),denominator};
        const Fraction last{select("i64",reversed,op("add i64",origin,"128"),op("sub i64","128",origin)),denominator};
        const auto takeFirst=select("i1",parallel,"false",compare("icmp sgt i64",first,enter));
        const auto takeLast=select("i1",parallel,"false",compare("icmp slt i64",last,exit));
        enter={select("i64",takeFirst,first.n,enter.n),select("i64",takeFirst,first.d,enter.d)};
        exit={select("i64",takeLast,last.n,exit.n),select("i64",takeLast,last.d,exit.d)};
    };
    restrictToAxis(au,du,true);
    restrictToAxis(av,dv,false);
    const auto inDiamond=[&](const std::string &u,const std::string &v,const std::string &half){
        const auto negativeHalf=op("sub i64","0",half);
        const auto innerU=op("and i1",op("icmp sgt i64",u,negativeHalf),op("icmp sle i64",u,half));
        const auto innerV=op("and i1",op("icmp sge i64",v,negativeHalf),op("icmp slt i64",v,half));
        const auto rightCorner=op("and i1",op("icmp eq i64",u,half),op("icmp eq i64",v,half));
        return op("or i1",op("and i1",innerU,innerV),op("and i1",rightCorner,yMajor));
    };
    const auto atEnter=[&](const std::string &origin,const std::string &delta){
        return op("add i64",op("mul i64",origin,enter.d),op("mul i64",delta,enter.n));
    };
    const auto contact=inDiamond(atEnter(au,du),atEnter(av,dv),op("mul i64","128",enter.d));
    const auto interval=compare("icmp slt i64",enter,exit);
    const auto point=op("and i1",compare("icmp eq i64",enter,exit),contact);
    const auto intersects=op("or i1",interval,point);
    const auto stopsInside=inDiamond(bu,bv,"128");
    const auto exits=op("and i1",op("and i1",valid,intersects),op("xor i1",stopsInside,"true"));
    return op("xor i1",exits,"true");
}

bool projectLineCoverageModule(std::string_view original,std::string_view lineSemantic,bool maskArea,bool modulateAlpha,bool aliased,std::string &variant)
{
    variant.clear();
    if(lineSemantic.empty())return false;
    ModuleText doc(original);
    Fields models,model,entries,entry,signatures,inputs,outputs;
    if(!doc.get("!dx.shaderModel",models)||models.size()!=1||!doc.get(models[0],model)||model.size()!=3||
        model[0]!="!\"ps\""||!doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entries[0],entry)||
        entry.size()!=5)return false;
    if(aliased&&entry[3]!="null"){
        Fields resources;
        if(!doc.get(entry[3],resources)||resources.size()!=4||resources[1]!="null")return false;
    }
    if(entry[2]=="null")signatures={"null","null","null"};
    else if(!doc.get(entry[2],signatures)||signatures.size()!=3)return false;
    if((signatures[0]!="null"&&!doc.get(signatures[0],inputs))||
        (signatures[1]!="null"&&!doc.get(signatures[1],outputs)))return false;
    std::uint32_t position=UINT32_MAX,inputId=0,inputReg=0;
    for(const auto &ref:inputs){
        Fields row;std::uint32_t id=0,kind=0,interpolation=0,start=0,rows=0;
        if(!doc.get(ref,row)||row.size()!=11||!value32(row[0],id)||id==UINT32_MAX||!value8(row[3],kind)||
            !value8(row[5],interpolation)||!value32(row[8],start)||!value32(row[6],rows))return false;
        if(kind==12||kind==15||(aliased&&kind==13)||interpolation==6||interpolation==7)return false;
        inputId=std::max(inputId,id+1);
        if(start!=UINT32_MAX){if(start>=32||rows>32-start)return false;inputReg=std::max(inputReg,start+rows);}
        if(kind==3){
            std::uint32_t type=0,cols=0,column=0;
            if(position!=UINT32_MAX||!value8(row[2],type)||type!=9||!value8(row[7],cols)||
                !value8(row[9],column)||column||!cols||start==UINT32_MAX)return false;
            position=id;
            if(cols<2){row[7]="i8 2";doc.set(ref,row);}
        }
    }
    std::uint32_t target=UINT32_MAX,alpha=0;
    for(const auto &ref:outputs){
        Fields row;std::uint32_t kind=0,id=0,column=0,columns=0;
        if(!doc.get(ref,row)||row.size()!=11||!value32(row[0],id)||!value8(row[3],kind))return false;
        if(kind==14||kind==17||kind==18||kind==19||kind==20)return false;
        if(!modulateAlpha||kind!=16)continue;
        Fields indices;std::uint32_t index=0;
        if(!doc.get(row[4],indices)||indices.empty()||!value32(indices[0],index))return false;
        if(index!=0)continue;
        if(!value8(row[9],column)||!value8(row[7],columns)||column>3||columns<=3-column)continue;
        if(target!=UINT32_MAX)return false;
        target=id;alpha=3-column;
    }
    if((modulateAlpha&&target==UINT32_MAX)||original.find("@dx.op.innerCoverage.")!=std::string_view::npos||
        original.find("@dx.op.sampleIndex.")!=std::string_view::npos||
        (!maskArea&&original.find("@dx.op.evalSampleIndex.")!=std::string_view::npos))return false;
    const auto indices=doc.add({"i32 0"});
    if(position==UINT32_MAX){
        if(inputReg>=32)return false;
        position=inputId++;
        inputs.push_back(doc.add({"i32 "+std::to_string(position),"!\"SV_Position\"","i8 9","i8 3",indices,"i8 4",
            "i32 1","i8 4","i32 "+std::to_string(inputReg++),"i8 0","null"}));
    }
    if(inputReg>=32)return false;
    const auto endpoints=inputId++;
    inputs.push_back(doc.add({"i32 "+std::to_string(endpoints),"!\""+std::string(lineSemantic)+"\"","i8 9","i8 0",indices,"i8 1",
        "i32 1","i8 4","i32 "+std::to_string(inputReg),"i8 0","null"}));
    if(signatures[0]=="null")signatures[0]=doc.add(inputs);else doc.set(signatures[0],inputs);
    if(entry[2]=="null"){entry[2]=doc.add(signatures);doc.set(entries[0],entry);}
    else doc.set(entry[2],signatures);
    std::string prefix="asb.line.coverage.";
    while(original.find(prefix)!=std::string_view::npos)prefix+='x';
    std::string prolog;
    std::uint32_t serial=0;
    const auto emit=[&](const std::string &instruction){
        const auto result="%"+prefix+std::to_string(serial++);
        prolog+="  "+result+" = "+instruction+"\n";return result;
    };
    const auto binary=[&](const char *op,const std::string &a,const std::string &b){
        return emit(std::string(op)+" float "+a+", "+b);
    };
    const auto nativeBinary=[&](unsigned op,const std::string &a,const std::string &b){
        return emit("call float @dx.op.binary.f32(i32 "+std::to_string(op)+", float "+a+", float "+b+")");
    };
    const auto nativeUnary=[&](unsigned op,const std::string &a){
        return emit("call float @dx.op.unary.f32(i32 "+std::to_string(op)+", float "+a+")");
    };
    const auto load=[&](std::uint32_t id,unsigned column){
        return emit("call float @dx.op.loadInput.f32(i32 4, i32 "+std::to_string(id)+", i32 0, i8 "+
            std::to_string(column)+", i32 undef)");
    };
    std::string coverage,absent;
    if(aliased)absent=aliasedLineMiss(emit,load,position,endpoints);
    else {
        const std::string zero="0.000000e+00",one="1.000000e+00",half="5.000000e-01";
        const auto clamp=[&](const std::string &v){return nativeBinary(36,one,nativeBinary(35,zero,v));};
        const auto divide=[&](const std::string &a,const std::string &b,const std::string &fallback){
            const auto valid=emit("fcmp one float "+b+", "+zero);
            const auto denominator=emit("select i1 "+valid+", float "+b+", float "+one);
            return emit("select i1 "+valid+", float "+binary("fdiv",a,denominator)+", float "+fallback);
        };
        const auto x=binary("fsub",load(position,0),half),y=binary("fsub",load(position,1),half);
        const auto ax=binary("fsub",load(endpoints,0),x),ay=binary("fsub",load(endpoints,1),y);
        const auto bx=binary("fsub",load(endpoints,2),x),by=binary("fsub",load(endpoints,3),y);
        const auto dx=binary("fsub",bx,ax),dy=binary("fsub",by,ay);
        const auto length2=binary("fadd",binary("fmul",dx,dx),binary("fmul",dy,dy));
        const auto positive=emit("fcmp ogt float "+length2+", "+zero);
        const auto safeLength=emit("select i1 "+positive+", float "+length2+", float "+one);
        const auto scale=binary("fmul",half,nativeUnary(25,safeLength));
        const auto nx=binary("fsub",zero,binary("fmul",dy,scale)),ny=binary("fmul",dx,scale);
        struct Point {std::string x,y;};
        const std::array<Point,4> quad{{
            {binary("fadd",ax,nx),binary("fadd",ay,ny)},
            {binary("fadd",bx,nx),binary("fadd",by,ny)},
            {binary("fsub",bx,nx),binary("fsub",by,ny)},
            {binary("fsub",ax,nx),binary("fsub",ay,ny)}
        }};
        std::string integral=zero;
        for(unsigned edge=0;edge<quad.size();++edge){
            const auto &a=quad[edge],&b=quad[(edge+1)%quad.size()];
            const auto edgeX=binary("fsub",b.x,a.x),edgeY=binary("fsub",b.y,a.y);
            const auto ya=clamp(a.y),yb=clamp(b.y),clippedY=binary("fsub",yb,ya);
            const auto ta=divide(binary("fsub",ya,a.y),edgeY,zero);
            const auto tb=divide(binary("fsub",yb,a.y),edgeY,zero);
            const auto xa=binary("fadd",a.x,binary("fmul",edgeX,ta));
            const auto xb=binary("fadd",a.x,binary("fmul",edgeX,tb));
            const auto lo=nativeBinary(36,xa,xb),hi=nativeBinary(35,xa,xb);
            const auto ca=clamp(lo),cb=clamp(hi);
            const auto trapezoid=binary("fmul",half,binary("fmul",binary("fadd",ca,cb),binary("fsub",cb,ca)));
            const auto upper=nativeBinary(35,zero,binary("fsub",hi,nativeBinary(35,lo,one)));
            const auto average=divide(binary("fadd",trapezoid,upper),binary("fsub",hi,lo),ca);
            const auto active=emit("fcmp one float "+clippedY+", "+zero);
            const auto contribution=emit("select i1 "+active+", float "+binary("fmul",clippedY,average)+", float "+zero);
            integral=binary("fadd",integral,contribution);
        }
        coverage=emit("select i1 "+positive+", float "+clamp(nativeUnary(6,integral))+", float "+zero);
        absent=emit("fcmp ole float "+coverage+", "+zero);
    }
    prolog+="  call void @dx.op.discard(i32 82, i1 "+absent+")\n";
    const auto entryStart=entry[0].find('@');if(entryStart==std::string::npos)return false;
    const auto entryName=entry[0].substr(entryStart);
    bool inEntry=false,inserted=false,stored=false;
    for(auto &line:doc.lines){
        const auto code=rawCode(line);
        if(begins(code,"define ")){inEntry=code.find(entryName+"(")!=std::string_view::npos;continue;}
        if(code=="}"){inEntry=false;continue;}
        if(!inEntry||code.empty()||code.back()==':')continue;
        RawCall call;std::uint32_t opcode=0,id=0,column=0;
        const bool parsed=rawCall(line,call)&&!call.args.empty()&&value32(call.args[0],opcode);
        if(maskArea&&parsed&&opcode==91&&call.name=="@dx.op.coverage.i32"){
            if(call.result.empty()||call.type!="i32"||call.args.size()!=1)return false;
            const auto physical="%"+prefix+std::to_string(serial++);
            line=rawRender(call,call.args,physical,true)+"  "+call.result+" = select i1 "+absent+", i32 0, i32 "+physical;
        }else if(modulateAlpha&&parsed&&opcode==5&&begins(call.name,"@dx.op.storeOutput.")&&
            call.args.size()==5&&value32(call.args[1],id)&&id==target&&
            value8(call.args[3],column)&&column==alpha){
            const auto type=call.name=="@dx.op.storeOutput.f16"?"half":call.name=="@dx.op.storeOutput.f32"?"float":"";
            const auto argument=std::string(type)+" ";
            if(!*type||!begins(call.args[4],argument))return false;
            const auto name="%"+prefix+std::to_string(serial++);
            auto factor=coverage;std::string modulation;
            if(*type=='h'){
                factor=name+".half";modulation+="  "+factor+" = fptrunc float "+coverage+" to half\n";
            }
            modulation+="  "+name+" = fmul "+call.args[4]+", "+factor+"\n";
            call.args[4]=argument+name;
            line=modulation+rawRender(call,call.args,call.result,true);stored=true;
        }
        if(!inserted){line=prolog+line;inserted=true;}
    }
    if(!inserted||(modulateAlpha&&!stored))return false;
    if(original.find("!\"dxbc2dxil ")!=std::string_view::npos&&!normalizeLegacyModule(doc))return false;
    bool declared=false;
    for(const auto &line:doc.lines){
        if(!declared&&(begins(rawCode(line),"attributes ")||begins(rawCode(line),"!"))){
            const auto declare=[&](const char *name,const char *declaration){
                if(original.find(name)==std::string_view::npos)variant+="declare "+std::string(declaration)+"\n";
            };
            declare("@dx.op.loadInput.f32(","float @dx.op.loadInput.f32(i32, i32, i32, i8, i32) nounwind readnone");
            if(!aliased)declare("@dx.op.binary.f32(","float @dx.op.binary.f32(i32, float, float) nounwind readnone");
            declare("@dx.op.unary.f32(","float @dx.op.unary.f32(i32, float) nounwind readnone");
            declare("@dx.op.discard(","void @dx.op.discard(i32, i1) nounwind");
            declared=true;
        }
        variant+=line;variant+='\n';
    }
    return declared;
}

static bool driverConstantLoad(ModuleText &doc,Fields &entry,std::string_view original,const std::string &prefix,
    std::string_view name,std::uint32_t space,std::uint32_t dwords,std::uint32_t minor,
    std::string &types,std::string &declarations,std::string &prolog,std::string &data,std::uint32_t registerRow=0);

static bool pruneShaderInputs(ModuleText &doc,Fields &inputs,bool conservative,bool trailingOnly=false)
{
    const auto inputReference=[](const RawCall &call){
        return begins(call.name,"@dx.op.loadInput.")||begins(call.name,"@dx.op.evalSnapped.")||
            begins(call.name,"@dx.op.evalCentroid.")||begins(call.name,"@dx.op.evalSampleIndex.")||
            begins(call.name,"@dx.op.attributeAtVertex.");
    };
    std::set<std::uint32_t> used;
    for(const auto &line:doc.lines){
        RawCall call;std::uint32_t id=0;
        if(!rawCall(line,call)||!inputReference(call)){
            if(!conservative){
                const auto code=rawCode(line);
                if(!begins(code,"declare ")&&code.find("dx.op.loadInput.")!=std::string_view::npos)return false;
            }
            continue;
        }
        if(call.args.size()<2||!value32(call.args[1],id))return false;
        used.insert(id);
    }
    std::uint32_t retainedRows=0;
    if(trailingOnly){
        for(const auto &ref:inputs){
            Fields row;std::uint32_t id=0,kind=0,start=0,rows=0;
            if(!doc.get(ref,row)||row.size()!=11||!value32(row[0],id)||!value8(row[3],kind)||
                !value32(row[6],rows)||!value32(row[8],start)||start>=32||!rows||rows>32-start)return false;
            if(kind||used.count(id))retainedRows=std::max(retainedRows,start+rows);
        }
        if(!retainedRows||retainedRows>=32)return false;
    }
    struct RetainedInput {std::string ref;Fields row;std::uint32_t start;};
    std::vector<RetainedInput> retained;
    std::map<std::uint32_t,std::uint32_t> remapped;
    std::array<bool,32> occupied{};
    for(const auto &ref:inputs){
        Fields row;std::uint32_t id=0,kind=0,mode=0,start=0,rows=0;
        if(!doc.get(ref,row)||row.size()!=11||!value32(row[0],id)||!value8(row[3],kind)||
            !value8(row[5],mode)||!value32(row[6],rows)||!value32(row[8],start))return false;
        if((conservative&&kind==15)||(!kind&&!used.count(id)&&mode!=6&&mode!=7&&start>=retainedRows))continue;
        const auto next=static_cast<std::uint32_t>(retained.size());
        if(!remapped.emplace(id,next).second)return false;
        row[0]="i32 "+std::to_string(next);
        if(start!=UINT32_MAX){
            if(start>=occupied.size()||rows>occupied.size()-start)return false;
            for(unsigned i=0;i<rows;++i)occupied[start+i]=true;
        }
        retained.push_back({ref,std::move(row),start});
    }
    std::array<unsigned,32> registers{};
    unsigned next=0;
    for(unsigned i=0;i<occupied.size();++i)if(occupied[i])registers[i]=next++;
    inputs.clear();
    for(auto &item:retained){
        if(conservative&&item.start!=UINT32_MAX)item.row[8]="i32 "+std::to_string(registers[item.start]);
        if(conservative){doc.set(item.ref,item.row);inputs.push_back(item.ref);}
        else inputs.push_back(doc.add(item.row));
    }
    for(auto &line:doc.lines){
        RawCall call;std::uint32_t id=0;
        if(!rawCall(line,call)||!inputReference(call))continue;
        if(call.args.size()<2||!value32(call.args[1],id))return false;
        const auto found=remapped.find(id);if(found==remapped.end())return false;
        if(id!=found->second){
            call.args[1]="i32 "+std::to_string(found->second);
            line=rawRender(call,call.args,call.result,true);
        }
    }
    return true;
}

bool projectVertexFetchModule(std::string_view original,std::uint32_t layout,std::string &variant)
{
    variant.clear();
    const auto reg=layout&31u,lanes=(layout>>5)&7u,offset=(layout&0x7fffffffu)>>9;
    const bool instance=(layout&256u)!=0,second=(layout>>31)!=0;
    const auto vertexFetchSpace=vertexFetchSpaces[second?1:0];
    ModuleText doc(original);
    Fields models,model,entries,entry,signatures,inputs;
    std::uint32_t minor=0;
    if(!lanes||lanes>4||!doc.get("!dx.shaderModel",models)||models.size()!=1||
        !doc.get(models[0],model)||model.size()!=3||model[0]!="!\"vs\""||!value32(model[2],minor)||
        !doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entries[0],entry)||entry.size()!=5||
        !doc.get(entry[2],signatures)||signatures.size()!=3||!doc.get(signatures[0],inputs)||
        inputs.size()!=VertexInputElements)return false;
    std::uint32_t inputId=UINT32_MAX,vertexId=UINT32_MAX;
    for(auto &ref:inputs){
        Fields row;std::uint32_t kind=0,start=0;
        if(!doc.get(ref,row)||row.size()!=11||!value8(row[3],kind)||!value32(row[8],start))return false;
        if(kind){
            if(!second||kind!=1||vertexId!=UINT32_MAX||!value32(row[0],vertexId))return false;
            continue;
        }
        if(start!=reg)continue;
        if(inputId!=UINT32_MAX||!value32(row[0],inputId)||row[6]!="i32 1"||row[9]!="i8 0")return false;
        const bool instanceId=instance||second;
        ref=doc.add({row[0],instanceId?"!\"SV_InstanceID\"":"!\"SV_VertexID\"","i8 5",instanceId?"i8 2":"i8 1",
            doc.add({"i32 0"}),"i8 0","i32 1","i8 1",row[8],"i8 0","null"});
    }
    const auto at=entry[0].find('@');
    if(inputId==UINT32_MAX||at==std::string::npos||(second&&(instance||vertexId==UINT32_MAX)))return false;
    signatures[0]=doc.add(inputs);doc.set(entry[2],signatures);
    std::string prefix="asb.fetch.";
    while(original.find(prefix)!=std::string_view::npos)prefix+='x';
    const auto var="%"+prefix;
    std::string types,declarations,prolog,data;
    if(!driverConstantLoad(doc,entry,original,prefix,second?"ASB_VertexFetch1":"ASB_VertexFetch",vertexFetchSpace,4,minor,
        types,declarations,prolog,data))return false;
    Fields resources,srvs,properties;
    if(!doc.get(entry[3],resources)||resources.size()!=4||(resources[0]!="null"&&!doc.get(resources[0],srvs)))return false;
    std::uint32_t srv=0;
    for(const auto &ref:srvs){
        Fields row;std::uint32_t id=0,space=0;
        if(!doc.get(ref,row)||row.size()!=9||!value32(row[0],id)||id==UINT32_MAX||
            !value32(row[3],space)||space==vertexFetchSpace)return false;
        srv=std::max(srv,id+1);
    }
    const auto space=std::to_string(static_cast<std::int32_t>(vertexFetchSpace));
    srvs.push_back(doc.add({"i32 "+std::to_string(srv),"%struct.ByteAddressBuffer* undef",second?"!\"ASB_VertexBuffer1\"":"!\"ASB_VertexBuffer\"",
        "i32 "+space,"i32 0","i32 1","i32 11","i32 0","null"}));
    resources[0]=doc.add(srvs);doc.set(entry[3],resources);
    if(entry[4]!="null"&&!doc.get(entry[4],properties))return false;
    if(properties.size()%2)return false;
    bool hasFlags=false;
    for(std::size_t i=0;i<properties.size();i+=2){
        if(properties[i]!="i32 0")continue;
        std::uint64_t flags=0;
        if(!value64(properties[i+1],flags))return false;
        properties[i+1]="i64 "+std::to_string(flags|16u);hasFlags=true;
    }
    if(!hasFlags)properties.insert(properties.begin(),{"i32 0","i64 16"});
    entry[4]=doc.add(properties);doc.set(entries[0],entry);
    const auto symbol=entry[0].substr(at)+"(";
    std::size_t insertion=SIZE_MAX;
    bool inEntry=false;
    unsigned used=0;
    for(std::size_t i=0;i<doc.lines.size();++i){
        auto &line=doc.lines[i];
        const auto code=rawCode(line);
        if(begins(code,"!dx.viewIdState = ")){line.clear();continue;}
        if(begins(code,"define ")){
            inEntry=code.find(symbol)!=std::string_view::npos;
            if(inEntry)insertion=i+1;
            continue;
        }
        if(code=="}"){inEntry=false;continue;}
        RawCall call;
        if(!rawCall(line,call)||!begins(call.name,"@dx.op.loadInput."))continue;
        std::uint32_t id=0,col=0;
        if(call.args.size()!=5||!value32(call.args[1],id))return false;
        if(id!=inputId)continue;
        if(!inEntry||call.result.empty()||call.args[2]!="i32 0"||!value8(call.args[3],col)||col>=4||
            (call.type!="i32"&&call.type!="float"))return false;
        used|=1u<<col;
        const auto value=col<lanes?var+"value"+std::to_string(col):col!=3?"0":call.type=="float"?"1065353216":"1";
        line="  "+call.result+(call.type=="float"?" = bitcast i32 "+value+" to float":" = add i32 "+value+", 0");
    }
    if(!used||insertion>=doc.lines.size())return false;
    if(original.find("%struct.ByteAddressBuffer = type")==std::string_view::npos)
        types+="%struct.ByteAddressBuffer = type { i32 }\n";
    if(original.find("%dx.types.ResRet.i32 = type")==std::string_view::npos)
        types+="%dx.types.ResRet.i32 = type { i32, i32, i32, i32, i32 }\n";
    if(original.find("@dx.op.loadInput.i32(")==std::string_view::npos)
        declarations+="declare i32 @dx.op.loadInput.i32(i32, i32, i32, i8, i32)\n";
    if(minor>=2&&original.find("@dx.op.rawBufferLoad.i32(")==std::string_view::npos)
        declarations+="declare %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32, %dx.types.Handle, i32, i32, i8, i32)\n";
    if(minor<2&&original.find("@dx.op.bufferLoad.i32(")==std::string_view::npos)
        declarations+="declare %dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32, %dx.types.Handle, i32, i32)\n";
    const auto emit=[&](const std::string &name,const std::string &operation){
        prolog+="  "+var+name+" = "+operation+"\n";return var+name;
    };
    const auto size=emit("size","extractvalue %dx.types.CBufRet.i32 "+data+", 0");
    const auto stride=emit("stride","extractvalue %dx.types.CBufRet.i32 "+data+", 1");
    const auto base=emit("base","extractvalue %dx.types.CBufRet.i32 "+data+", 2");
    auto index=emit("id","call i32 @dx.op.loadInput.i32(i32 4, i32 "+std::to_string(second?vertexId:inputId)+", i32 0, i8 0, i32 undef)");
    if(instance){
        const auto step=emit("step","extractvalue %dx.types.CBufRet.i32 "+data+", 3");
        const auto fixed=emit("fixed","icmp eq i32 "+step+", 0");
        const auto divisor=emit("divisor","select i1 "+fixed+", i32 1, i32 "+step);
        const auto quotient=emit("instance","udiv i32 "+index+", "+divisor);
        index=emit("relative","select i1 "+fixed+", i32 0, i32 "+quotient);
    }
    const auto vertex=emit("vertex","add i32 "+index+", "+base);
    const auto extent=std::to_string(offset+lanes*4);
    const auto enough=emit("enough","icmp uge i32 "+size+", "+extent);
    const auto remain=emit("remaining","sub i32 "+size+", "+extent);
    const auto fixed=emit("constant","icmp eq i32 "+stride+", 0");
    const auto divisor=emit("divisor.stride","select i1 "+fixed+", i32 1, i32 "+stride);
    const auto last=emit("last","udiv i32 "+remain+", "+divisor);
    const auto fits=emit("fits","icmp ule i32 "+vertex+", "+last);
    const auto validIndex=emit("in.range","or i1 "+fixed+", "+fits);
    const auto valid=emit("valid","and i1 "+enough+", "+validIndex);
    prolog+="  br i1 "+valid+", label "+var+"read, label "+var+"join\n"+prefix+"read:\n";
    std::string buffer;
    if(minor>=6){
        const auto handle=emit("binding","call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 0, i32 0, i32 "+space+", i8 0 }, i32 0, i1 false)");
        buffer=emit("buffer","call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle "+handle+", %dx.types.ResourceProperties { i32 11, i32 0 })");
    }else buffer=emit("buffer","call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 "+std::to_string(srv)+", i32 0, i1 false)");
    const auto start=emit("start","mul i32 "+vertex+", "+stride);
    std::string merges;
    for(unsigned c=0;c<lanes;++c){
        if(!(used&(1u<<c)))continue;
        const auto n=std::to_string(c);
        const auto address=emit("address"+n,"add i32 "+start+", "+std::to_string(offset+4*c));
        const auto loaded=emit("load"+n,minor>=2?
            "call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, %dx.types.Handle "+buffer+", i32 "+address+", i32 undef, i8 1, i32 4)":
            "call %dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32 68, %dx.types.Handle "+buffer+", i32 "+address+", i32 undef)");
        const auto bits=emit("bits"+n,"extractvalue %dx.types.ResRet.i32 "+loaded+", 0");
        merges+="  "+var+"value"+n+" = phi i32 [ 0, "+var+"begin ], [ "+bits+", "+var+"read ]\n";
    }
    while(insertion<doc.lines.size()&&rawCode(doc.lines[insertion]).empty())++insertion;
    if(insertion==doc.lines.size())return false;
    auto &first=doc.lines[insertion];
    const auto label=rawCode(first);
    if(label.back()!=':'&&!begins(entry[0],"void ()* @"))return false;
    const auto target=label.back()==':'?std::string(label.substr(0,label.size()-1)):"0";
    first=prefix+"begin:\n"+prolog+"  br label "+var+"join\n"+prefix+"join:\n"+merges+"  br label %"+target+"\n"+first;
    if(original.find("!\"dxbc2dxil ")!=std::string_view::npos&&!normalizeLegacyModule(doc))return false;
    bool typesWritten=false,declarationsWritten=false;
    for(const auto &line:doc.lines){
        const auto code=rawCode(line);
        if(!typesWritten&&(begins(code,"define ")||begins(code,"declare ")||begins(code,"@"))){variant+=types;typesWritten=true;}
        if(!declarationsWritten&&(begins(code,"attributes ")||begins(code,"!"))){variant+=declarations;declarationsWritten=true;}
        variant+=line+"\n";
    }
    return typesWritten&&declarationsWritten;
}

bool pruneVertexInputModule(std::string_view original,std::string &variant,bool trailingOnly)
{
    variant.clear();
    ModuleText doc(original);
    Fields entries,entry,signatures,inputs;
    if(!doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entries[0],entry)||entry.size()!=5||
        !doc.get(entry[2],signatures)||signatures.size()!=3||!doc.get(signatures[0],inputs)||
        inputs.size()<VertexInputElements)return false;
    const auto declared=inputs.size();
    if(!pruneShaderInputs(doc,inputs,false,trailingOnly)||inputs.size()==declared)return false;
    signatures[0]=inputs.empty()?"null":doc.add(inputs);
    doc.set(entry[2],signatures);
    for(auto &line:doc.lines)if(begins(trim(line),"!dx.viewIdState = "))line.clear();
    if(original.find("!\"dxbc2dxil ")!=std::string_view::npos&&!normalizeLegacyModule(doc))return false;
    for(const auto &line:doc.lines)variant+=line+"\n";
    return true;
}

bool projectForcedTriangleCoverageModule(std::string_view original,std::string_view triangleSemantic,bool allowSampleFrequency,
    unsigned applicationClipPlanes,bool fourSided,bool dynamicPattern,bool polygonFacing,std::string &variant,bool &sampleFrequency,
    unsigned rasterSamples,bool singleSampleBroadcast,bool suppressFragments,bool conservative,bool logicalVisibility,bool logicalVisibilityAvailable,
    bool earlyLogicalVisibility,const RasterSidecarPlan *sidecar)
{
    variant.clear();sampleFrequency=original.find("@dx.op.sampleIndex.i32(")!=std::string_view::npos;
    const bool nativeAliasedLine=triangleSemantic.empty();
    if(singleSampleBroadcast&&(!nativeAliasedLine||dynamicPattern||allowSampleFrequency))return false;
    if(suppressFragments&&!singleSampleBroadcast)return false;
    const bool conservativeProjected=conservative&&dynamicPattern;
    if(sidecar&&(!conservative||conservativeProjected||sidecar->keySemantic.empty()||!sidecar->replay.recordStride))return false;
    const bool conservativeOutputless=conservativeProjected&&allowSampleFrequency&&rasterSamples==projectedRasterSamples;
    const bool conservativeBroadcast=conservativeProjected&&!allowSampleFrequency&&rasterSamples==1u;
    if(conservativeBroadcast&&!logicalVisibilityAvailable)return false;
    if(earlyLogicalVisibility&&(!logicalVisibility||!conservativeBroadcast))return false;
    if(conservative&&(nativeAliasedLine||fourSided||singleSampleBroadcast||suppressFragments||
        (conservativeProjected&&(rasterSamples>projectedRasterSamples||
            (!conservativeOutputless&&allowSampleFrequency)))))return false;
    if(logicalVisibility&&(!conservativeProjected||!logicalVisibilityAvailable))return false;
    const auto logicalSamples=singleSampleBroadcast?1u:rasterSamples;
    if(!conservative&&!singleSampleBroadcast&&logicalSamples!=projectedRasterSamples&&
        (!dynamicPattern||(logicalSamples!=4u&&logicalSamples!=8u)))return false;
    if(!conservative&&original.find("@dx.op.innerCoverage.")!=std::string_view::npos)return false;
    if(applicationClipPlanes>ForcedRasterMaxApplicationPlanes||
        (conservative&&(!rasterSamples||rasterSamples>32||(rasterSamples&(rasterSamples-1)))))return false;
    const bool clipCoverage=conservative&&applicationClipPlanes!=0;
    const unsigned clipRows=clipCoverage?(3*applicationClipPlanes+3)/4:0;
    const ForcedRasterClipLayout layout(conservative?0u:applicationClipPlanes,fourSided);
    ModuleText doc(original);
    Fields models,model,entries,entry,signatures,inputs;
    std::uint32_t major=0,minor=0;
    if(!doc.get("!dx.shaderModel",models)||models.size()!=1||!doc.get(models[0],model)||model.size()!=3||
        model[0]!="!\"ps\""||!value32(model[1],major)||major!=6||!value32(model[2],minor)||
        !doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entries[0],entry)||
        entry.size()!=5)return false;
    bool earlyVisibility=earlyLogicalVisibility;
    if(logicalVisibility&&entry[4]!="null"){
        Fields props;
        if(!doc.get(entry[4],props)||props.size()%2)return false;
        for(std::size_t i=0;i<props.size();i+=2){
            std::uint32_t tag=0;
            if(!value32(props[i],tag))return false;
            if(!tag){
                std::uint64_t flags=0;
                if(!value64(props[i+1],flags))return false;
                earlyVisibility|=(flags&8u)!=0;
            }
        }
    }
    const bool lateVisibility=logicalVisibility&&!earlyVisibility;
    if(entry[2]=="null")signatures={"null","null","null"};
    else if(!doc.get(entry[2],signatures)||signatures.size()!=3)return false;
    if(signatures[0]!="null"&&!doc.get(signatures[0],inputs))return false;
    if(conservative&&!inputs.empty()){
        if(!pruneShaderInputs(doc,inputs,true))return false;
        doc.set(signatures[0],inputs);
    }
    std::uint32_t position=UINT32_MAX,positionMode=4,sampleIndexId=UINT32_MAX,frontFace=UINT32_MAX,inputId=0,inputReg=0;
    std::map<std::uint32_t,std::uint32_t> interpolants;
    std::set<std::uint32_t> widenedInterpolants;
    bool centroid=original.find("@dx.op.evalCentroid.")!=std::string_view::npos;
    Fields retainedInputs;
    for(const auto &ref:inputs){
        Fields row;std::uint32_t id=0,kind=0,mode=0,start=0,rows=0;
        if(!doc.get(ref,row)||row.size()!=11||!value32(row[0],id)||id>UINT32_MAX-layout.rows-4||
            !value8(row[3],kind)||!value8(row[5],mode)||!value32(row[8],start)||!value32(row[6],rows))return false;
        if(kind==15){if(!conservative)return false;continue;}
        if(mode>=8)return false;
        retainedInputs.push_back(ref);
        sampleFrequency|=kind==12||mode==6||mode==7;
        inputId=std::max(inputId,id+1);
        if(start!=UINT32_MAX){if(start>=32||rows>32-start)return false;inputReg=std::max(inputReg,start+rows);}
        if(kind==3){
            std::uint32_t type=0,columns=0,column=0;
            if(position!=UINT32_MAX||!value8(row[2],type)||type!=9||!value8(row[7],columns)||
                !value8(row[9],column)||column||!columns||start==UINT32_MAX)return false;
            if(mode==0){
                for(const auto &line:doc.lines){
                    RawCall call;std::uint32_t input=0;
                    if(rawCall(line,call)&&call.args.size()>=2&&
                        (begins(call.name,"@dx.op.loadInput.")||begins(call.name,"@dx.op.evalSnapped.")||
                         begins(call.name,"@dx.op.evalCentroid.")||begins(call.name,"@dx.op.evalSampleIndex.")||
                         begins(call.name,"@dx.op.attributeAtVertex."))&&value32(call.args[1],input)&&input==id)return false;
                }
                mode=4;
                row[5]="i8 4";
                doc.set(ref,row);
            }
            if(mode!=4&&mode!=5&&mode!=7)return false;
            position=id;positionMode=mode;centroid|=mode==5;
            if(!nativeAliasedLine){
                row[5]="i8 4";
                if(columns<2)row[7]="i8 2";
                doc.set(ref,row);
            }
        }else if(!kind){
            if(mode>=2&&!nativeAliasedLine){
                std::uint32_t componentType=0;
                if(!value8(row[2],componentType))return false;
                if(componentType==8&&conservative){
                    widenedInterpolants.insert(id);row[2]="i8 9";
                }else if(componentType!=9)return false;
                centroid|=mode==3||mode==5;
                row[5]="i8 4";doc.set(ref,row);
            }
            if(!interpolants.emplace(id,mode).second)return false;
        }else if(kind==12){
            if(sampleIndexId!=UINT32_MAX||start!=UINT32_MAX)return false;
            sampleIndexId=id;
        }else if(kind==13){
            if(frontFace!=UINT32_MAX||mode!=1)return false;
            frontFace=id;
        }else if(mode==3||mode>=5)return false;
    }
    if(conservative)inputs=std::move(retainedInputs);
    if(sampleFrequency&&(!allowSampleFrequency||nativeAliasedLine))return false;
    const bool conservativeBanked=conservativeOutputless&&sampleFrequency;
    if(logicalVisibility&&sampleFrequency)return false;
    if(conservativeOutputless&&clipCoverage&&!conservativeBanked&&!logicalVisibilityAvailable)return false;
    std::uint32_t first=0,positionProjectionId=0,clipProjectionId=0,coverageOutputId=UINT32_MAX;
    bool syntheticCoverageOutput=false;
    std::uint32_t sidecarKey=UINT32_MAX;
    std::map<std::uint32_t,const RasterSidecarField *> sidecarInputs;
    if(!nativeAliasedLine){
        if(!conservative&&inputReg+layout.rows+2+clipRows+(position==UINT32_MAX)>32)return false;
        const auto zeroIndex=doc.add({"i32 0"});
        if(position==UINT32_MAX){
            position=inputId++;
            inputs.push_back(doc.add({"i32 "+std::to_string(position),"!\"SV_Position\"","i8 9","i8 3",zeroIndex,"i8 4",
                "i32 1","i8 4","i32 "+std::to_string(inputReg++),"i8 0","null"}));
        }
        if(sampleFrequency&&sampleIndexId==UINT32_MAX)
            inputs.push_back(doc.add({"i32 "+std::to_string(inputId++),"!\"SV_SampleIndex\"","i8 5","i8 12",zeroIndex,"i8 1",
                "i32 1","i8 1","i32 -1","i8 -1","null"}));
        if(sidecar){
            sidecarKey=inputId++;
            inputs.push_back(doc.add({"i32 "+std::to_string(sidecarKey),"!\""+sidecar->keySemantic+"\"","i8 5","i8 0",zeroIndex,"i8 1",
                "i32 1","i8 1","i32 "+std::to_string(inputReg++),"i8 0","null"}));
        }
        const auto resolveMetadata=[&](std::uint32_t id,std::string_view semantic,unsigned index,unsigned component,unsigned columns){
            const auto f=std::find_if(sidecar->fields.begin(),sidecar->fields.end(),[&](const auto &field){
                return field.metadata&&field.name==semantic&&field.index==index&&field.component==component&&field.columns==columns;
            });
            return f!=sidecar->fields.end()&&sidecarInputs.emplace(id,&*f).second;
        };
        first=inputId;
        const auto name="!\""+std::string(triangleSemantic)+"\"";
        for(unsigned row=0;row<layout.rows;++row){
            const auto indices=row?doc.add({"i32 "+std::to_string(row)}):zeroIndex;
            const auto components=std::min(4u,layout.components+unsigned(sampleFrequency&&(!conservative||conservativeBanked))-row*4);
            if(sidecar){if(!resolveMetadata(first+row,triangleSemantic,row,2,components))return false;continue;}
            inputs.push_back(doc.add({"i32 "+std::to_string(first+row),name,"i8 4","i8 0",indices,"i8 1",
                "i32 1","i8 "+std::to_string(components),"i32 "+std::to_string(inputReg+row),"i8 0","null"}));
        }
        positionProjectionId=first+layout.rows;
        for(unsigned plane=0;plane<2;++plane){
            const auto indices=plane?doc.add({"i32 1"}):zeroIndex;
            if(sidecar){if(!resolveMetadata(positionProjectionId+plane,std::string(triangleSemantic)+"_ZW",plane,3,3))return false;continue;}
            inputs.push_back(doc.add({"i32 "+std::to_string(positionProjectionId+plane),"!\""+std::string(triangleSemantic)+"_ZW\"","i8 9","i8 0",
                indices,"i8 1","i32 1","i8 3","i32 "+std::to_string(inputReg+layout.rows+plane),"i8 0","null"}));
        }
        clipProjectionId=positionProjectionId+2;
        for(unsigned row=0;row<clipRows;++row){
            const auto indices=row?doc.add({"i32 "+std::to_string(row)}):zeroIndex;
            if(sidecar){if(!resolveMetadata(clipProjectionId+row,std::string(triangleSemantic)+"_CLIP",row,3,std::min(4u,3*applicationClipPlanes-row*4)))return false;continue;}
            inputs.push_back(doc.add({"i32 "+std::to_string(clipProjectionId+row),"!\""+std::string(triangleSemantic)+"_CLIP\"",
                "i8 9","i8 0",indices,"i8 1","i32 1","i8 "+std::to_string(std::min(4u,3*applicationClipPlanes-row*4)),
                "i32 "+std::to_string(inputReg+layout.rows+2+row),"i8 0","null"}));
        }
        if(clipCoverage||conservativeOutputless||conservativeProjected){
            Fields outputs;
            if(signatures[1]!="null"&&!doc.get(signatures[1],outputs))return false;
            std::uint32_t outputId=0;
            for(const auto &ref:outputs){
                Fields row;std::uint32_t id=0,kind=0;
                if(!doc.get(ref,row)||row.size()!=11||!value32(row[0],id)||id==UINT32_MAX||!value8(row[3],kind))return false;
                outputId=std::max(outputId,id+1);
                if(kind==14){
                    if(coverageOutputId!=UINT32_MAX)return false;
                    coverageOutputId=id;
                }
            }
            if(conservativeOutputless&&!conservativeBanked&&coverageOutputId!=UINT32_MAX&&!logicalVisibilityAvailable)return false;
            if(coverageOutputId==UINT32_MAX&&clipCoverage&&!conservativeBanked){
                coverageOutputId=outputId;syntheticCoverageOutput=true;
                outputs.push_back(doc.add({"i32 "+std::to_string(coverageOutputId),"!\"SV_Coverage\"","i8 5","i8 14",
                    zeroIndex,"i8 0","i32 1","i8 1","i32 -1","i8 -1","null"}));
                if(signatures[1]=="null")signatures[1]=doc.add(outputs);else doc.set(signatures[1],outputs);
            }
        }
        if(conservative){
            bool native16=false;
            if(!shaderNativeLowPrecision(doc,entry,native16)||!repackProjectedInputSignature(doc,inputs,native16))return false;
        }
        if(signatures[0]=="null")signatures[0]=doc.add(inputs);else doc.set(signatures[0],inputs);
        if(entry[2]=="null"){entry[2]=doc.add(signatures);doc.set(entries[0],entry);}
        else doc.set(entry[2],signatures);
    }
    std::string prefix="asb.forced.coverage.";
    while(original.find(prefix)!=std::string_view::npos)prefix+='x';
    std::string prolog;
    auto *emission=&prolog;
    unsigned serial=0;
    const auto emit=[&](const std::string &instruction){
        const auto result="%"+prefix+std::to_string(serial++);
        *emission+="  "+result+" = "+instruction+"\n";return result;
    };
    const auto op=[&](const char *instruction,const std::string &a,const std::string &b){
        return emit(std::string(instruction)+" "+a+", "+b);
    };
    std::string sidecarHandle,sidecarAddress;
    const auto load=[&](const char *type,const char *suffix,std::uint32_t id,unsigned col){
        const auto found=sidecarInputs.find(id);
        if(found!=sidecarInputs.end()){
            const auto address=op("add i32",sidecarAddress,std::to_string(found->second->offset+col*4));
            const auto data=minor>=2?
                emit("call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, %dx.types.Handle "+sidecarHandle+", i32 "+address+", i32 undef, i8 1, i32 4)"):
                emit("call %dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32 68, %dx.types.Handle "+sidecarHandle+", i32 "+address+", i32 undef)");
            const auto value=emit("extractvalue %dx.types.ResRet.i32 "+data+", 0");
            return std::string_view(type)=="float"?emit("bitcast i32 "+value+" to float"):value;
        }
        return emit(std::string("call ")+type+" @dx.op.loadInput."+suffix+"(i32 4, i32 "+std::to_string(id)+
            ", i32 0, i8 "+std::to_string(col)+", i32 undef)");
    };
    using XY=std::array<std::string,2>;
    std::string constantTypes,constantDeclarations;
    if(sidecar){
        Fields resourceNames,resources,uavs;
        if(doc.get("!dx.resources",resourceNames)){
            if(resourceNames.size()!=1||entry[3]!=resourceNames[0]||!doc.get(entry[3],resources)||resources.size()!=4)return false;
        }else{
            if(entry[3]!="null")return false;
            resources={"null","null","null","null"};entry[3]=doc.add(resources);
            doc.set("!dx.resources",{entry[3]});
        }
        if(resources[1]!="null"&&!doc.get(resources[1],uavs))return false;
        std::uint32_t id=0;
        for(const auto &ref:uavs){
            Fields row;std::uint32_t existing=0,space=0;
            if(!doc.get(ref,row)||row.size()!=11||!value32(row[0],existing)||existing==UINT32_MAX||
                !value32(row[3],space)||space==conservativeRecordSpace)return false;
            id=std::max(id,existing+1);
        }
        const auto space=std::to_string(static_cast<std::int32_t>(conservativeRecordSpace));
        uavs.push_back(doc.add({"i32 "+std::to_string(id),"%struct.RWByteAddressBuffer* undef",
            "!\"ASB_ProjectionRecords\"","i32 "+space,"i32 0","i32 1","i32 11","i1 false","i1 false","i1 false","null"}));
        if(resources[1]=="null"){resources[1]=doc.add(uavs);doc.set(entry[3],resources);}
        else doc.set(resources[1],uavs);
        doc.set(entries[0],entry);
        const auto addType=[&](std::string_view name,std::string_view body){
            if(original.find(std::string(name)+" = type")==std::string_view::npos)
                constantTypes+=std::string(name)+" = type "+std::string(body)+"\n";
        };
        const auto declare=[&](std::string_view name,std::string_view signature){
            if(original.find(std::string(name)+"(")==std::string_view::npos)
                constantDeclarations+="declare "+std::string(signature)+"\n";
        };
        addType("%dx.types.Handle","{ i8* }");
        addType("%struct.RWByteAddressBuffer","{ i32 }");
        addType("%dx.types.ResRet.i32","{ i32, i32, i32, i32, i32 }");
        if(minor>=6){
            addType("%dx.types.ResBind","{ i32, i32, i32, i8 }");
            addType("%dx.types.ResourceProperties","{ i32, i32 }");
            declare("@dx.op.createHandleFromBinding","%dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1)");
            declare("@dx.op.annotateHandle","%dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties)");
            const auto raw=emit("call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 0, i32 0, i32 "+space+", i8 1 }, i32 0, i1 false)");
            sidecarHandle=emit("call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle "+raw+", %dx.types.ResourceProperties { i32 4107, i32 0 })");
        }else{
            declare("@dx.op.createHandle","%dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1)");
            sidecarHandle=emit("call %dx.types.Handle @dx.op.createHandle(i32 57, i8 1, i32 "+std::to_string(id)+", i32 0, i1 false)");
        }
        if(minor>=2)declare("@dx.op.rawBufferLoad.i32","%dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32, %dx.types.Handle, i32, i32, i8, i32) nounwind readonly");
        else declare("@dx.op.bufferLoad.i32","%dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32, %dx.types.Handle, i32, i32) nounwind readonly");
        const auto key=load("i32","i32",sidecarKey,0);
        sidecarAddress=op("add i32",op("mul i32",key,std::to_string(3*sidecar->replay.recordStride)),"16");
    }
    std::array<std::string,4> pattern;
    if(singleSampleBroadcast||(conservative&&!conservativeProjected))pattern.fill("0");
    else if(!dynamicPattern){
        for(unsigned axis=0;axis<2;++axis)for(unsigned bank=0;bank<2;++bank){
            std::uint32_t word=0;
            for(unsigned lane=0;lane<8;++lane)
                word|=(static_cast<std::uint32_t>(projectedRasterSampleOffsets[bank*8+lane][axis])&15u)<<(lane*4);
            pattern[2*axis+bank]=std::to_string(word);
        }
    }else if(!nativeAliasedLine||original.find("@dx.op.renderTargetGetSamplePosition(")!=std::string_view::npos||
        original.find("@dx.op.evalSampleIndex.")!=std::string_view::npos){
        std::string data;
        if(!driverConstantLoad(doc,entry,original,prefix,"ASB_RasterSamplePattern",lineRasterSpace,
            4*(projectedRasterPatternRow+1),minor,constantTypes,constantDeclarations,prolog,data,projectedRasterPatternRow))return false;
        doc.set(entries[0],entry);
        for(unsigned i=0;i<pattern.size();++i)
            pattern[i]=emit("extractvalue %dx.types.CBufRet.i32 "+data+", "+std::to_string(i));
    }
    const auto unpackPosition=[&](const std::string &word,const std::string &shift){
        return op("ashr i32",op("shl i32",op("lshr i32",word,shift),"28"),"28");
    };
    std::string depth,reciprocal,mask="0",empty,logicalSample,innerCoverage,logicalBank,physicalCoverage;
    XY center,planeOrigin;
    std::array<std::string,3> depthPlane,reciprocalPlane;
    const auto floatOffset=[&](const std::string &offset){
        return op("fmul float",emit("sitofp i32 "+offset+" to float"),"6.250000e-02");
    };
    const XY centerOffset{"0","0"};
    const auto planeAt=[&](const std::array<std::string,3> &plane,const XY &offset){
        XY local;
        for(unsigned axis=0;axis<2;++axis)
            local[axis]=op("fadd float",op("fsub float",center[axis],planeOrigin[axis]),floatOffset(offset[axis]));
        return op("fadd float",op("fadd float",plane[0],op("fmul float",plane[1],local[0])),
            op("fmul float",plane[2],local[1]));
    };
    bool nativeSamplePosition=false;
    const auto sampleAt=[&](const std::string &index){
        if(singleSampleBroadcast)return XY{"0","0"};
        if(conservative&&!conservativeProjected){
            nativeSamplePosition=true;
            const auto sample=emit("call %dx.types.SamplePos @dx.op.renderTargetGetSamplePosition(i32 76, i32 "+index+")");
            XY offset;
            for(unsigned axis=0;axis<2;++axis){
                const auto value=emit("extractvalue %dx.types.SamplePos "+sample+", "+std::to_string(axis));
                offset[axis]=emit("fptosi float "+op("fmul float",value,"1.600000e+01")+" to i32");
            }
            return offset;
        }
        const auto valid=op("icmp ult i32",index,std::to_string(logicalSamples));
        const auto lower=op("icmp ult i32",index,"8");
        const auto shift=op("shl i32",op("and i32",index,"7"),"2");
        XY offset;
        for(unsigned axis=0;axis<offset.size();++axis){
            const auto word=emit("select i1 "+lower+", i32 "+pattern[2*axis]+", i32 "+pattern[2*axis+1]);
            const auto signedOffset=unpackPosition(word,shift);
            offset[axis]=emit("select i1 "+valid+", i32 "+signedOffset+", i32 0");
        }
        return offset;
    };
    if(!nativeAliasedLine){
        for(unsigned coefficient=0;coefficient<3;++coefficient){
            depthPlane[coefficient]=load("float","f32",positionProjectionId,coefficient);
            reciprocalPlane[coefficient]=load("float","f32",positionProjectionId+1,coefficient);
        }
        const auto pixelCenter=[&](unsigned col){
            const auto value=load("float","f32",position,col);
            if(!sampleFrequency)return value;
            return op("fadd float",emit("call float @dx.op.unary.f32(i32 27, float "+value+")"),"5.000000e-01");
        };
        const auto fixedPosition=[&](const std::string &center){
            return emit("fptosi float "+op("fmul float",center,"2.560000e+02")+" to i64");
        };
        const auto vertex=[&](std::uint32_t id,unsigned col){
            return emit("sext i32 "+load("i32","i32",id,col)+" to i64");
        };
        std::vector<XY> polygon(layout.vertices);
        for(unsigned i=0;i<polygon.size();++i)
            polygon[i]={vertex(first+(i*2)/4,i*2%4),vertex(first+(i*2+1)/4,(i*2+1)%4)};
        const auto n=load("i32","i32",first+(2*layout.vertices)/4,(2*layout.vertices)%4);
        const auto validCount=op("and i1",op("icmp uge i32",n,conservative?"1":"3"),
            op("icmp ule i32",n,std::to_string(layout.vertices)));
        center={pixelCenter(0),pixelCenter(1)};
        for(unsigned axis=0;axis<2;++axis)planeOrigin[axis]=op("fmul float",
            emit("sitofp i64 "+polygon[0][axis]+" to float"),"3.906250e-03");
        depth=planeAt(depthPlane,centerOffset);
        reciprocal=planeAt(reciprocalPlane,centerOffset);
        const XY pixel{fixedPosition(center[0]),fixedPosition(center[1])};
        const auto sub=[&](const XY &a,const XY &b){return XY{op("sub i64",a[0],b[0]),op("sub i64",a[1],b[1])};};
        const auto determinant=[&](const XY &a,const XY &b){
            return op("sub i64",op("mul i64",a[0],b[1]),op("mul i64",a[1],b[0]));
        };
        const auto select=[&](const std::string &condition,const std::string &a,const std::string &b){
            return emit("select i1 "+condition+", i64 "+a+", i64 "+b);
        };
        struct EdgeValues { std::string dx,dy,center,inclusive,inactive; };
        std::vector<EdgeValues> edges(layout.vertices);
        std::vector<XY> next(layout.vertices);
        std::string area="0";
        for(unsigned i=0;i<edges.size();++i){
            auto &edge=edges[i];
            const auto active=op("icmp ult i32",std::to_string(i),n);
            if(i+1<edges.size()){
                const auto follow=op("icmp ult i32",std::to_string(i+1),n);
                next[i]={select(follow,polygon[i+1][0],polygon[0][0]),select(follow,polygon[i+1][1],polygon[0][1])};
            }else next[i]=polygon[0];
            area=op("add i64",area,select(active,determinant(polygon[i],next[i]),"0"));
            edge.inactive=op("xor i1",active,"true");
        }
        const auto positive=op("icmp sgt i64",area,"0");
        const auto nondegenerate=op("and i1",validCount,op("icmp ne i64",area,"0"));
        const auto orient=[&](const std::string &a){return select(positive,a,op("sub i64","0",a));};
        for(unsigned i=0;i<edges.size();++i){
            const auto delta=sub(next[i],polygon[i]);
            auto &edge=edges[i];
            edge.dx=orient(delta[0]);edge.dy=orient(delta[1]);
            edge.center=determinant({edge.dx,edge.dy},sub(pixel,polygon[i]));
            const auto horizontal=op("icmp eq i64",edge.dy,"0");
            edge.inclusive=op("or i1",op("icmp slt i64",edge.dy,"0"),
                op("and i1",horizontal,op("icmp sgt i64",edge.dx,"0")));
            edge.inactive=op("or i1",edge.inactive,op("and i1",horizontal,op("icmp eq i64",edge.dx,"0")));
        }
        if(conservative){
            const auto absolute=[&](const std::string &v){return select(op("icmp slt i64",v,"0"),op("sub i64","0",v),v);};
            std::string outer=validCount,inner=nondegenerate;
            for(const auto &edge:edges){
                const auto radius=op("mul i64",op("add i64",absolute(edge.dx),absolute(edge.dy)),"129");
                outer=op("and i1",outer,op("or i1",edge.inactive,op("icmp sge i64",edge.center,op("sub i64","0",radius))));
                inner=op("and i1",inner,op("or i1",edge.inactive,op("icmp sgt i64",edge.center,radius)));
            }
            for(unsigned axis=0;axis<2;++axis){
                auto lower=polygon[0][axis],upper=lower;
                for(unsigned i=1;i<polygon.size();++i){
                    const auto active=op("icmp ult i32",std::to_string(i),n);
                    const auto value=polygon[i][axis];
                    lower=select(op("and i1",active,op("icmp slt i64",value,lower)),value,lower);
                    upper=select(op("and i1",active,op("icmp sgt i64",value,upper)),value,upper);
                }
                outer=op("and i1",outer,op("and i1",op("icmp sge i64",pixel[axis],op("sub i64",lower,"129")),
                    op("icmp sle i64",pixel[axis],op("add i64",upper,"129"))));
            }
            auto innerOuter=outer;
            if(clipCoverage){
                outer=op("and i1",outer,op("fcmp ogt float",reciprocal,"0.000000e+00"));
                innerOuter=outer;
                std::vector<std::array<std::string,3>> clipPlanes(applicationClipPlanes);
                for(unsigned i=0;i<clipPlanes.size();++i){
                    auto &plane=clipPlanes[i];
                    for(unsigned coefficient=0;coefficient<3;++coefficient){
                        const unsigned element=3*i+coefficient;
                        plane[coefficient]=load("float","f32",clipProjectionId+element/4,element%4);
                    }
                    const auto dx=emit("call float @dx.op.unary.f32(i32 6, float "+plane[1]+")");
                    const auto dy=emit("call float @dx.op.unary.f32(i32 6, float "+plane[2]+")");
                    const auto margin=op("fmul float",op("fadd float",dx,dy),"5.0390625e-01");
                    inner=op("and i1",inner,op("fcmp ogt float",planeAt(plane,centerOffset),margin));
                }
                for(unsigned sample=0;sample<rasterSamples;++sample){
                    const auto offset=sampleAt(std::to_string(sample));
                    auto covered=op("fcmp ogt float",planeAt(reciprocalPlane,offset),"0.000000e+00");
                    for(const auto &plane:clipPlanes)
                        covered=op("and i1",covered,op("fcmp oge float",planeAt(plane,offset),"0.000000e+00"));
                    const auto bit=emit("select i1 "+covered+", i32 "+std::to_string(1u<<sample)+", i32 0");
                    mask=op("or i32",mask,bit);
                }
                physicalCoverage=emit("call i32 @dx.op.coverage.i32(i32 91)");
                if(conservativeProjected){
                    const auto covered=op("and i1",outer,op("icmp ne i32",physicalCoverage,"0"));
                    mask=emit("select i1 "+covered+", i32 "+mask+", i32 0");
                }else mask=emit("select i1 "+outer+", i32 "+op("and i32",mask,physicalCoverage)+", i32 0");
                outer=op("and i1",outer,op("icmp ne i32",mask,"0"));
            }
            if(conservativeProjected&&!clipCoverage){
                physicalCoverage=emit("call i32 @dx.op.coverage.i32(i32 91)");
                const auto covered=op("and i1",outer,op("icmp ne i32",physicalCoverage,"0"));
                mask=emit("select i1 "+covered+", i32 "+std::to_string((1u<<logicalSamples)-1)+", i32 0");
            }
            innerCoverage=emit("zext i1 "+op("and i1",innerOuter,inner)+" to i32");
            empty=op("xor i1",outer,"true");
            auto kill=empty;
            if(sampleFrequency){
                logicalSample=emit("call i32 @dx.op.sampleIndex.i32(i32 90)");
                if(conservativeBanked){
                    const auto element=layout.components;
                    logicalBank=load("i32","i32",first+element/4,element%4);
                    logicalSample=op("add i32",logicalBank,logicalSample);
                }
                if(clipCoverage){
                    const auto bit=op("and i32",mask,op("shl i32","1",op("and i32",logicalSample,"31")));
                    kill=op("or i1",empty,op("icmp eq i32",bit,"0"));
                }
            }
            prolog+="  call void @dx.op.discard(i32 82, i1 "+kill+")\n";
        }else{
        for(unsigned i=0;i<logicalSamples;++i){
            const auto shift=std::to_string((i%8)*4);
            const auto fixedOffset=[&](unsigned axis){
                if(!dynamicPattern)return std::to_string(projectedRasterSampleOffsets[i][axis]*16);
                return emit("sext i32 "+op("shl i32",unpackPosition(pattern[2*axis+i/8],shift),"4")+" to i64");
            };
            const auto sx=fixedOffset(0),sy=fixedOffset(1);
            std::string inside=nondegenerate;
            for(const auto &edge:edges){
                const auto relative=op("sub i64",op("mul i64",edge.dx,sy),op("mul i64",edge.dy,sx));
                const auto distance=op("add i64",edge.center,relative);
                const auto hit=op("or i1",op("icmp sgt i64",distance,"0"),
                    op("and i1",op("icmp eq i64",distance,"0"),edge.inclusive));
                inside=op("and i1",inside,op("or i1",edge.inactive,hit));
            }
            const auto bit=emit("select i1 "+inside+", i32 "+std::to_string(1u<<i)+", i32 0");
            mask=op("or i32",mask,bit);
        }
        empty=op("icmp eq i32",mask,"0");
        if(sampleFrequency){
            const auto element=layout.components;
            const auto bank=load("i32","i32",first+element/4,element%4);
            const auto native=emit("call i32 @dx.op.sampleIndex.i32(i32 90)");
            logicalSample=op("add i32",bank,native);
            const auto index=op("and i32",logicalSample,std::to_string(logicalSamples-1));
            const auto bit=op("and i32",mask,op("shl i32","1",index));
            const auto kill=op("or i1",op("icmp eq i32",bit,"0"),
                op("icmp uge i32",logicalSample,std::to_string(logicalSamples)));
            prolog+="  call void @dx.op.discard(i32 82, i1 "+kill+")\n";
        }else prolog+="  call void @dx.op.discard(i32 82, i1 "+empty+")\n";
        }
    }
    const auto currentSampleOffset=sampleFrequency?sampleAt(logicalSample):centerOffset;
    auto centroidOffset=centerOffset;
    if(centroid&&!nativeAliasedLine&&!conservative){
        const auto firstSample=emit("call i32 @dx.op.unaryBits.i32(i32 32, i32 "+mask+")");
        const auto partial=op("and i1",op("xor i1",empty,"true"),
            op("icmp ne i32",mask,std::to_string((1u<<logicalSamples)-1)));
        const auto index=emit("select i1 "+partial+", i32 "+firstSample+", i32 "+std::to_string(logicalSamples));
        centroidOffset=sampleAt(index);
    }
    bool needsSnapped=false,needsHalfSnapped=false,needsHalfLoad=false,needsFloatLoad=!nativeAliasedLine;
    const auto snapped=[&](const std::string &id,const std::string &row,const std::string &column,const XY &offset,bool half=false){
        needsHalfSnapped|=half;needsSnapped|=!half;
        return std::string(half?"call half @dx.op.evalSnapped.f16(i32 87, ":"call float @dx.op.evalSnapped.f32(i32 87, ")+
            id+", "+row+", "+column+", i32 "+offset[0]+", i32 "+offset[1]+")";
    };
    const auto sampleReciprocal=[&](const XY &offset){
        return planeAt(reciprocalPlane,offset);
    };
    const auto copyFloat=[](const std::string &name,const std::string &value){
        return "  "+name+" = select i1 true, float "+value+", float "+value;
    };

    const auto entryStart=entry[0].find('@');if(entryStart==std::string::npos)return false;
    const auto entryName=entry[0].substr(entryStart);
    if(suppressFragments)prolog+="  call void @dx.op.discard(i32 82, i1 true)\n";
    const std::string logicalVisibleSlot=lateVisibility?"%"+prefix+"visible.slot":std::string{};
    const std::string logicalAliveSlot=lateVisibility?"%"+prefix+"alive.slot":std::string{};
    if(lateVisibility){
        prolog.insert(0,"  "+logicalVisibleSlot+" = alloca i32, align 4\n  "+logicalAliveSlot+" = alloca i32, align 4\n");
        prolog+="  store i32 "+mask+", i32* "+logicalVisibleSlot+", align 4\n";
        prolog+="  store i32 1, i32* "+logicalAliveSlot+", align 4\n";
    }
    bool inEntry=false,inserted=false,changed=suppressFragments;
    std::map<std::string,XY> positions;
    std::set<const std::string *> positionSites;
    for(auto &line:doc.lines){
        const auto code=rawCode(line);
        if(begins(code,"define ")){inEntry=code.find(entryName+"(")!=std::string_view::npos;continue;}
        if(code=="}"){inEntry=false;continue;}
        if(code.empty()||code.back()==':')continue;
        RawCall call;std::uint32_t opcode=0;
        std::string replacement;
        emission=&replacement;
        const bool parsed=rawCall(line,call);
        if(parsed&&!nativeAliasedLine&&(call.name=="@dx.op.loadInput.f32"||
            (conservative&&call.name=="@dx.op.loadInput.f16"))&&call.args.size()==5){
            std::uint32_t id=0,column=0;
            if(!value32(call.args[1],id)||!value8(call.args[3],column))return false;
            const auto field=interpolants.find(id);
            if(id==position&&(column>=2||sampleFrequency||positionMode!=4)){
                if(!inEntry||column>=4||call.result.empty())return false;
                const bool atOffset=positionMode!=4;
                const auto &offset=positionMode==7?currentSampleOffset:centroidOffset;
                if(column<2){
                    if(atOffset){
                        const auto delta=floatOffset(offset[column]);
                        replacement+="  "+call.result+" = fadd float "+center[column]+", "+delta;
                    }else replacement+=copyFloat(call.result,center[column]);
                }else if(column==2){
                    const auto value=atOffset?planeAt(depthPlane,offset):depth;
                    replacement+=copyFloat(call.result,value);
                }else{
                    const auto value=atOffset?sampleReciprocal(offset):reciprocal;
                    replacement+="  "+call.result+" = fdiv float 1.000000e+00, "+value;
                }
            }else if(field!=interpolants.end()&&field->second>=2&&(field->second!=4||widenedInterpolants.count(id))){
                if(!inEntry||call.result.empty())return false;
                const bool half=call.type=="half";
                if(half&&!widenedInterpolants.count(id))return false;
                const auto mode=field->second;
                const bool atOffset=mode!=2&&mode!=4;
                const bool perspective=mode==2||mode==3||mode==6;
                const auto &offset=mode>=6?currentSampleOffset:centroidOffset;
                std::string numerator;
                if(atOffset)numerator=emit(snapped(call.args[1],call.args[2],call.args[3],offset));
                else{
                    numerator="%"+prefix+std::to_string(serial++);
                    if(half){call.name="@dx.op.loadInput.f32";call.type="float";}
                    replacement+=rawRender(call,call.args,numerator,true);
                }
                if(perspective){
                    const auto denominator=atOffset?sampleReciprocal(offset):reciprocal;
                    if(half)numerator=emit("fdiv float "+numerator+", "+denominator);
                    else replacement+="  "+call.result+" = fdiv float "+numerator+", "+denominator;
                }else if(!half)replacement+=copyFloat(call.result,numerator);
                if(half)replacement+="  "+call.result+" = fptrunc float "+numerator+" to half";
            }
        }else if(parsed&&(fourSided||(nativeAliasedLine&&!polygonFacing))&&frontFace!=UINT32_MAX&&call.args.size()==5&&
            begins(call.name,"@dx.op.loadInput.")&&
            call.args[1]=="i32 "+std::to_string(frontFace)){
            if(!inEntry||call.result.empty())return false;
            if(call.type=="i32")replacement="  "+call.result+" = add i32 0, -1";
            else if(call.type=="i1")replacement="  "+call.result+" = or i1 false, true";
            else return false;
        }else if(parsed&&call.name=="@dx.op.sampleIndex.i32"){
            if(!inEntry||!sampleFrequency||call.type!="i32"||call.result.empty()||call.args.size()!=1||
                !value32(call.args[0],opcode)||opcode!=90)return false;
            replacement="  "+call.result+" = add i32 0, "+logicalSample;
        }else if(conservative&&parsed&&call.name=="@dx.op.innerCoverage.i32"){
            if(!inEntry||call.result.empty()||call.type!="i32"||call.args.size()!=1||
                !value32(call.args[0],opcode)||opcode!=92)return false;
            replacement="  "+call.result+" = add i32 0, "+innerCoverage;
        }else if(parsed&&(call.name=="@dx.op.coverage.i32"||((!conservative||conservativeProjected)&&call.name=="@dx.op.renderTargetGetSampleCount"))){
            if(!inEntry||call.type!="i32"||call.result.empty()||call.args.size()!=1||!value32(call.args[0],opcode)||
                (opcode!=91&&opcode!=77))return false;
            if(conservativeProjected)replacement="  "+call.result+" = add i32 0, "+(opcode==91?mask:std::to_string(logicalSamples));
            else if(clipCoverage)replacement="  "+call.result+" = add i32 0, "+mask;
            else if(conservative){
                const auto physical="%"+prefix+std::to_string(serial++);
                replacement=rawRender(call,call.args,physical,true);
                replacement+="\n  "+call.result+" = select i1 "+empty+", i32 0, i32 "+physical;
            }else if(opcode==91&&nativeAliasedLine){
                const auto physical="%"+prefix+std::to_string(serial++);
                replacement=rawRender(call,call.args,physical,true);
                const auto covered=op("icmp ne i32",singleSampleBroadcast?physical:op("and i32",physical,"1"),"0");
                replacement+="  "+call.result+" = select i1 "+covered+", i32 "+
                    std::to_string((1u<<logicalSamples)-1)+", i32 0";
            }else replacement="  "+call.result+" = add i32 0, "+(opcode==91?mask:std::to_string(logicalSamples));
        }else if(lateVisibility&&parsed&&call.name=="@dx.op.discard"){
            if(!inEntry||call.args.size()!=2||!value32(call.args[0],opcode)||opcode!=82||!begins(call.args[1],"i1 "))return false;
            const auto prior=emit("load i32, i32* "+logicalAliveSlot+", align 4");
            const auto survives=emit("zext i1 "+op("xor i1",call.args[1].substr(3),"true")+" to i32");
            replacement+="  store i32 "+op("and i32",prior,survives)+", i32* "+logicalAliveSlot+", align 4\n";
            replacement+=rawRender(call,call.args,{},true);
        }else if((clipCoverage||conservativeBanked||conservativeProjected)&&parsed&&call.name=="@dx.op.storeOutput.i32"&&call.args.size()==5&&
            call.args[1]=="i32 "+std::to_string(coverageOutputId)){
            if(!inEntry||!begins(call.args[4],"i32 "))return false;
            auto args=call.args;
            auto outputMask=op("and i32",args[4].substr(4),mask);
            if(conservativeBroadcast){
                outputMask=emit("select i1 "+op("icmp ne i32",mask,"0")+", i32 "+op("and i32",args[4].substr(4),physicalCoverage)+", i32 0");
                if(lateVisibility)replacement+="  store i32 "+emit("zext i1 "+op("icmp ne i32",outputMask,"0")+" to i32")+
                    ", i32* "+logicalVisibleSlot+", align 4\n";
            }else if(conservativeProjected&&!conservativeBanked){
                const auto logicalOutput=conservativeOutputless?outputMask:
                    emit("select i1 "+op("icmp ne i32",op("and i32",args[4].substr(4),"1"),"0")+", i32 "+mask+", i32 0");
                if(lateVisibility)replacement+="  store i32 "+logicalOutput+", i32* "+logicalVisibleSlot+", align 4\n";
                outputMask=emit("zext i1 "+op("icmp ne i32",logicalOutput,"0")+" to i32");
            }else if(conservativeBanked)outputMask=op("and i32",op("lshr i32",outputMask,logicalBank),
                std::to_string((1u<<projectedNativeSampleGroup)-1u));
            args[4]="i32 "+outputMask;
            replacement+=rawRender(call,args,{},true);
        }else if(clipCoverage&&syntheticCoverageOutput&&inEntry&&code=="ret void"){
            const auto clipOutputMask=conservativeBroadcast?
                emit("select i1 "+op("icmp ne i32",mask,"0")+", i32 "+physicalCoverage+", i32 0"):
                conservativeProjected?emit("zext i1 "+op("icmp ne i32",mask,"0")+" to i32"):mask;
            replacement+="  call void @dx.op.storeOutput.i32(i32 5, i32 "+std::to_string(coverageOutputId)+
                ", i32 0, i8 0, i32 "+clipOutputMask+")\n"+line;
        }else if((!conservative||conservativeProjected)&&parsed&&call.name=="@dx.op.renderTargetGetSamplePosition"){
            if(!inEntry||call.type!="%dx.types.SamplePos"||call.result.empty()||call.args.size()!=2||
                !value32(call.args[0],opcode)||opcode!=76||!begins(call.args[1],"i32 "))return false;
            const auto offset=sampleAt(call.args[1].substr(4));
            const auto x=floatOffset(offset[0]),y=floatOffset(offset[1]);
            if(!positions.emplace(call.result,XY{call.result,y}).second)return false;
            replacement+=copyFloat(call.result,x);
            positionSites.insert(&line);
        }else if(parsed&&((!singleSampleBroadcast&&begins(call.name,"@dx.op.evalSampleIndex."))||
            (!nativeAliasedLine&&(begins(call.name,"@dx.op.evalSnapped.")||begins(call.name,"@dx.op.evalCentroid."))))){
            if(!inEntry||call.result.empty()||call.args.size()<4||!value32(call.args[0],opcode))return false;
            std::uint32_t id=0;
            if(!value32(call.args[1],id))return false;
            const auto field=interpolants.find(id);
            if(field==interpolants.end())return false;
            const auto mode=field->second;
            if(mode==1){
                if(call.type!="float"&&call.type!="half")return false;
                const std::string suffix=call.type=="half"?"f16":"f32";
                call.name="@dx.op.loadInput."+suffix;
                const Fields args{"i32 4",call.args[1],call.args[2],call.args[3],"i32 undef"};
                replacement=rawRender(call,args,call.result,true);
                if(suffix=="f16")needsHalfLoad=true;else needsFloatLoad=true;
            }else{
                const bool half=call.type=="half",widened=half&&widenedInterpolants.count(id);
                if((half&&!nativeAliasedLine&&!widened)||(!half&&call.type!="float")||mode<2||mode>7)return false;
                XY offset;
                if(opcode==87&&call.args.size()==6&&begins(call.args[4],"i32 ")&&begins(call.args[5],"i32 "))
                    offset={call.args[4].substr(4),call.args[5].substr(4)};
                else if(opcode==88&&call.args.size()==5&&begins(call.args[4],"i32 "))
                    offset=sampleAt(call.args[4].substr(4));
                else if(opcode==89&&call.args.size()==4)offset=centroidOffset;
                else return false;
                const auto operation=snapped(call.args[1],call.args[2],call.args[3],offset,half&&!widened);
                if(!nativeAliasedLine&&(mode==2||mode==3||mode==6)){
                    const auto numerator=emit(operation),denominator=sampleReciprocal(offset);
                    if(widened){
                        const auto value=emit("fdiv float "+numerator+", "+denominator);
                        replacement+="  "+call.result+" = fptrunc float "+value+" to half";
                    }else replacement+="  "+call.result+" = fdiv float "+numerator+", "+denominator;
                }else if(widened)replacement+="  "+call.result+" = fptrunc float "+emit(operation)+" to half";
                else replacement+="  "+call.result+" = "+operation;
            }
        }
        if(!replacement.empty()){line=std::move(replacement);changed=true;}
        if(inEntry&&!inserted){line=prolog+line;inserted=true;}
    }
    if(!inserted)return false;
    if(nativeAliasedLine&&!changed)return true;
    if(!positions.empty())for(auto &line:doc.lines){
        if(positionSites.count(&line))continue;
        bool substituted=false;
        const auto code=rawCode(line);
        const auto equal=code.find(" = extractvalue %dx.types.SamplePos ");
        if(equal!=std::string_view::npos){
            const auto operands=code.substr(equal+std::string_view(" = extractvalue %dx.types.SamplePos ").size());
            const auto separator=operands.find(',');
            if(separator!=std::string_view::npos){
                const auto binding=positions.find(std::string(trim(operands.substr(0,separator))));
                if(binding!=positions.end()){
                    const auto component=trim(operands.substr(separator+1));
                    if(component!="0"&&component!="1")return false;
                    line=copyFloat(std::string(trim(code.substr(0,equal))),binding->second[component=="1"]);
                    substituted=true;
                }
            }
        }
        if(!substituted){
            bool escapes=false;
            rawReferences(line,[&](std::string_view ref){escapes|=positions.count(std::string(ref))!=0;});
            if(escapes)return false;
        }
    }
    if(!nativeAliasedLine){
        Fields props;
        if(entry[4]!="null"&&!doc.get(entry[4],props))return false;
        if(props.size()%2)return false;
        const std::uint64_t int64Ops=(1ull<<20)|(sidecar?1ull<<4:0);
        bool found=false;
        for(std::size_t i=0;i<props.size();i+=2){
            std::uint32_t tag=0;if(!value32(props[i],tag))return false;
            if(tag)continue;
            std::uint64_t flags=0;if(found||!value64(props[i+1],flags))return false;
            props[i+1]="i64 "+std::to_string((conservative?flags&~(1ull<<10):flags)|int64Ops);found=true;
        }
        if(!found)props.insert(props.begin(),{"i32 0","i64 "+std::to_string(int64Ops)});
        if(entry[4]=="null"){entry[4]=doc.add(props);doc.set(entries[0],entry);}
        else doc.set(entry[4],props);
    }
    if(original.find("!\"dxbc2dxil ")!=std::string_view::npos&&!normalizeLegacyModule(doc))return false;
    if(conservative&&frontFace!=UINT32_MAX){
        Fields validator,version;std::uint32_t validatorMajor=0,validatorMinor=0;
        if(!doc.get("!dx.valver",validator)||validator.size()!=1||!doc.get(validator[0],version)||
            version.size()!=2||!value32(version[0],validatorMajor)||!value32(version[1],validatorMinor))return false;
        if(validatorMajor==1&&validatorMinor<2)doc.set("!dx.valver",{doc.add({"i32 1","i32 2"})});
    }
    if(conservative&&nativeSamplePosition&&original.find("%dx.types.SamplePos = type")==std::string_view::npos)
        constantTypes+="%dx.types.SamplePos = type { float, float }\n";
    if(conservative&&nativeSamplePosition&&original.find("@dx.op.renderTargetGetSamplePosition(")==std::string_view::npos)
        constantDeclarations+="declare %dx.types.SamplePos @dx.op.renderTargetGetSamplePosition(i32, i32) nounwind readnone\n";
    bool declared=false,typesWritten=constantTypes.empty();
    for(const auto &line:doc.lines){
        const auto code=rawCode(line);
        if(conservative&&begins(code,"declare i32 @dx.op.innerCoverage.i32("))continue;
        if(!typesWritten&&(begins(code,"define ")||begins(code,"declare ")||begins(code,"@"))){
            variant+=constantTypes;typesWritten=true;
        }
        if(!declared&&(begins(rawCode(line),"attributes ")||begins(rawCode(line),"!"))){
            variant+=constantDeclarations;
            if(needsFloatLoad&&original.find("@dx.op.loadInput.f32(")==std::string_view::npos)
                variant+="declare float @dx.op.loadInput.f32(i32, i32, i32, i8, i32) nounwind readnone\n";
            if(!nativeAliasedLine&&original.find("@dx.op.loadInput.i32(")==std::string_view::npos)
                variant+="declare i32 @dx.op.loadInput.i32(i32, i32, i32, i8, i32) nounwind readnone\n";
            if(needsHalfLoad&&original.find("@dx.op.loadInput.f16(")==std::string_view::npos)
                variant+="declare half @dx.op.loadInput.f16(i32, i32, i32, i8, i32) nounwind readnone\n";
            if(needsSnapped&&original.find("@dx.op.evalSnapped.f32(")==std::string_view::npos)
                variant+="declare float @dx.op.evalSnapped.f32(i32, i32, i32, i8, i32, i32) nounwind readnone\n";
            if(needsHalfSnapped&&original.find("@dx.op.evalSnapped.f16(")==std::string_view::npos)
                variant+="declare half @dx.op.evalSnapped.f16(i32, i32, i32, i8, i32, i32) nounwind readnone\n";
            if(sampleFrequency&&original.find("@dx.op.sampleIndex.i32(")==std::string_view::npos)
                variant+="declare i32 @dx.op.sampleIndex.i32(i32) nounwind readnone\n";
            if((sampleFrequency||clipCoverage)&&original.find("@dx.op.unary.f32(")==std::string_view::npos)
                variant+="declare float @dx.op.unary.f32(i32, float) nounwind readnone\n";
            if((clipCoverage||conservativeProjected)&&original.find("@dx.op.coverage.i32(")==std::string_view::npos)
                variant+="declare i32 @dx.op.coverage.i32(i32) nounwind readnone\n";
            if(clipCoverage&&original.find("@dx.op.storeOutput.i32(")==std::string_view::npos)
                variant+="declare void @dx.op.storeOutput.i32(i32, i32, i32, i8, i32) nounwind\n";
            if(centroid&&!nativeAliasedLine&&original.find("@dx.op.unaryBits.i32(")==std::string_view::npos)
                variant+="declare i32 @dx.op.unaryBits.i32(i32, i32) nounwind readnone\n";
            if((!nativeAliasedLine||suppressFragments)&&original.find("@dx.op.discard(")==std::string_view::npos)
                variant+="declare void @dx.op.discard(i32, i1) nounwind\n";
            declared=true;
        }
        variant+=line;variant+='\n';
    }
    if(!declared||!typesWritten)return false;
    if(logicalVisibility){
        std::string counted;
        if(!instrumentQueryModule(variant,ShaderStage::Fragment,counted,nullptr,true,false,mask,logicalVisibleSlot,logicalAliveSlot))return false;
        variant=std::move(counted);
    }
    return true;
}

bool projectEarlyTypedUavStoresModule(std::string_view original,std::uint64_t slots,std::string &variant)
{
    variant.clear();
    if(!slots||(original.find("@dx.op.bufferStore.i32")==std::string_view::npos&&
        original.find("@dx.op.textureStore.i32")==std::string_view::npos))return false;
    ModuleText doc(original);
    Fields models,model,entries,entry,properties,signatures,inputs,resources,uavs;
    if(!doc.get("!dx.shaderModel",models)||models.size()!=1||!doc.get(models[0],model)||model.size()!=3||model[0]!="!\"ps\""||
        !doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entries[0],entry)||entry.size()!=5||
        !doc.get(entry[4],properties)||properties.size()%2||!doc.get(entry[2],signatures)||signatures.size()!=3||
        !doc.get(signatures[0],inputs)||!doc.get(entry[3],resources)||resources.size()!=4||!doc.get(resources[1],uavs))return false;
    std::uint64_t shaderFlags=0;
    for(std::size_t i=0;i<properties.size();i+=2)
        if(properties[i]=="i32 0"&&!value64(properties[i+1],shaderFlags))return false;
    if(!(shaderFlags&8u))return false;
    bool sampleFrequency=false;
    for(const auto &ref:inputs){
        Fields input;std::uint32_t kind=0,interpolation=0;
        if(!doc.get(ref,input)||input.size()!=11||!value8(input[3],kind)||!value8(input[5],interpolation))return false;
        sampleFrequency|=kind==12||interpolation==6||interpolation==7;
    }
    if(!sampleFrequency)return false;
    struct Range { std::uint32_t base,count,kind; };
    std::map<std::uint32_t,Range> ranges;
    for(const auto &ref:uavs){
        Fields element;std::uint32_t id=0,space=0,base=0,count=0,kind=0;
        if(!doc.get(ref,element)||element.size()!=11||!value32(element[0],id)||!value32(element[3],space)||
            !value32(element[4],base)||!value32(element[5],count)||!value32(element[6],kind))return false;
        if(!space&&count&&element[7]=="i1 false"&&element[8]=="i1 false"&&element[9]=="i1 false"&&
            (kind==1||kind==2||kind==4||kind==6||kind==7||kind==10))ranges.emplace(id,Range{base,count,kind});
    }
    if(ranges.empty())return false;
    std::map<std::string,std::uint32_t,std::less<>> handles;
    std::string prefix="asb.earlystore.";while(original.find(prefix)!=std::string_view::npos)prefix+="x";
    unsigned serial=0;
    for(auto &line:doc.lines){
        if(begins(rawCode(line),"define "))handles.clear();
        RawCall call;std::uint32_t opcode=0;
        if(!rawCall(line,call)||call.args.empty()||!value32(call.args[0],opcode))continue;
        const auto &args=call.args;
        if(opcode==57&&call.name=="@dx.op.createHandle"&&args.size()==5&&args[1]=="i8 1"&&args[4]=="i1 false"){
            std::uint32_t range=0,slot=0;
            if(call.result.empty()||!value32(args[2],range)||!value32(args[3],slot)||slot>=64||!(slots&(UINT64_C(1)<<slot)))continue;
            const auto found=ranges.find(range);
            if(found!=ranges.end()&&slot>=found->second.base&&slot-found->second.base<found->second.count)
                handles.emplace(call.result,found->second.kind);
        }
        const bool texture=opcode==67&&call.name=="@dx.op.textureStore.i32";
        const bool buffer=opcode==69&&call.name=="@dx.op.bufferStore.i32";
        constexpr std::string_view handleType="%dx.types.Handle ";
        if((!texture&&!buffer)||call.type!="void"||args.size()!=(texture?10u:9u)||args.back()!="i8 15"||
            !begins(args[1],handleType))continue;
        const auto handle=handles.find(std::string_view(args[1]).substr(handleType.size()));
        if(handle==handles.end()||(handle->second==10)!=buffer)continue;
        const auto component=texture?5u:4u;
        if(!begins(args[component],"i32 ")||!begins(args[2],"i32 ")||!begins(args[3],"i32 ")||
            (texture&&!begins(args[4],"i32 ")))return false;
        line="  %"+prefix+std::to_string(serial++)+
            " = call i32 @dx.op.atomicBinOp.i32(i32 78, "+args[1]+", i32 8, "+args[2]+", "+
            args[3]+", "+(texture?args[4]:"i32 undef")+", "+args[component]+")";
    }
    if(!serial)return false;
    bool declared=original.find("declare i32 @dx.op.atomicBinOp.i32(")!=std::string_view::npos;
    for(const auto &line:doc.lines){
        const auto code=rawCode(line);
        if(!declared&&(begins(code,"attributes ")||begins(code,"!"))){
            variant+="declare i32 @dx.op.atomicBinOp.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32) nounwind\n";
            declared=true;
        }
        variant+=line+'\n';
    }
    return declared;
}

bool specializeRasterSampleCountModule(std::string_view original,std::uint32_t samples,std::string &variant)
{
    variant.clear();
    if(!samples)return false;
    constexpr std::string_view intrinsic="@dx.op.renderTargetGetSampleCount";
    ModuleText doc(original);
    bool changed=false;
    for(auto &line:doc.lines){
        const auto text=rawCode(line);
        if(text.find(intrinsic)==std::string_view::npos)continue;
        if(begins(text,"declare i32 @dx.op.renderTargetGetSampleCount(")){
            line.clear();continue;
        }
        RawCall call;
        std::uint32_t opcode=0;
        if(!rawCall(text,call)||call.name!=intrinsic||call.type!="i32"||call.result.empty()||
            call.args.size()!=1||!value32(call.args.front(),opcode)||opcode!=77)return false;
        line="  "+call.result+" = add i32 0, "+std::to_string(samples);
        changed=true;
    }
    if(!changed)return false;
    for(const auto &line:doc.lines){variant+=line;variant+='\n';}
    return true;
}

bool hoistInputDerivativeModule(std::string_view original,std::string &variant)
{
    variant.clear();
    if(original.find("@dx.op.unary.")==std::string_view::npos||
        (original.find("@dx.op.loadInput.")==std::string_view::npos&&original.find("@dx.op.cbufferLoad")==std::string_view::npos))return false;
    ModuleText doc(original);Fields models,model,entries,entry;
    if(!doc.get("!dx.shaderModel",models)||models.size()!=1||!doc.get(models[0],model)||
        model.size()!=3||model[0]!="!\"ps\""||!doc.get("!dx.entryPoints",entries)||
        entries.size()!=1||!doc.get(entries[0],entry)||entry.size()!=5)return false;
    const auto symbolAt=entry[0].find('@');if(symbolAt==std::string::npos)return false;
    const auto symbol=entry[0].substr(symbolAt);
    std::size_t begin=doc.lines.size(),end=doc.lines.size(),insertion=doc.lines.size();
    for(std::size_t i=0;i<doc.lines.size();++i){
        const auto line=rawCode(doc.lines[i]);
        if(begin==doc.lines.size()){
            if(begins(line,"define ")&&line.find(symbol+"(")!=std::string_view::npos&&line.back()=='{')begin=i+1;
            continue;
        }
        if(line=="}"){end=i;break;}
        if(insertion==doc.lines.size()&&(begins(line,"br ")||begins(line,"switch ")||
            begins(line,"ret ")||line=="unreachable"))insertion=i;
    }
    if(begin>=insertion||insertion>=end)return false;
    struct Input {RawCall call;std::size_t line;};
    std::map<std::string,Input> inputs;
    std::set<std::string> uniformCbvs,uniformHeapHandles;
    std::map<std::string,RawCall> uniformRecords;
    std::map<std::string,std::string> uniformScalars;
    constexpr std::string_view handleType="%dx.types.Handle ";
    const auto handleName=[&](const std::string &arg){
        return begins(arg,handleType)?arg.substr(handleType.size()):std::string{};
    };
    for(std::size_t i=begin;i<end;++i){
        RawCall call;std::uint32_t op=0,sig=0,row=0,column=0,axis=0;
        if(rawCall(doc.lines[i],call)&&!call.result.empty()&&!call.args.empty()&&value32(call.args[0],op)){
            if(begins(call.name,"@dx.op.loadInput.")&&op==4&&call.args.size()==5&&value32(call.args[1],sig)&&
                value32(call.args[2],row)&&value8(call.args[3],column)&&
                (call.args[4]=="i32 undef"||value32(call.args[4],axis))){
                const auto result=call.result;inputs.emplace(result,Input{std::move(call),i});continue;
            }
            if(call.type=="%dx.types.Handle"){
                if(call.name=="@dx.op.createHandle"&&op==57&&call.args.size()==5&&value8(call.args[1],sig)&&sig==2&&
                    value32(call.args[2],row)&&value32(call.args[3],column)&&call.args[4]=="i1 false")uniformCbvs.insert(call.result);
                else if(call.name=="@dx.op.createHandleFromBinding"&&op==217&&call.args.size()==4&&
                    value32(call.args[2],row)&&call.args[3]=="i1 false"){
                    constexpr std::string_view bindingType="%dx.types.ResBind ";Fields binding;
                    if(begins(call.args[1],bindingType)&&tuple("!"+std::string(trim(std::string_view(call.args[1]).substr(bindingType.size()))),binding)&&
                        binding.size()==4&&value32(binding[0],sig)&&value32(binding[1],column)&&value32(binding[2],axis)&&
                        value8(binding[3],row)&&row==2)uniformCbvs.insert(call.result);
                }else if(call.name=="@dx.op.createHandleFromHeap"&&op==218&&call.args.size()==4&&value32(call.args[1],row)&&
                    call.args[2]=="i1 false"&&call.args[3]=="i1 false")uniformHeapHandles.insert(call.result);
                else if(call.name=="@dx.op.annotateHandle"&&op==216&&call.args.size()==3){
                    constexpr std::string_view propertiesType="%dx.types.ResourceProperties ";Fields properties;
                    if(begins(call.args[2],propertiesType)&&tuple("!"+std::string(trim(std::string_view(call.args[2]).substr(propertiesType.size()))),properties)&&
                        properties.size()==2&&value32(properties[0],sig)&&(sig&255)==13&&value32(properties[1],row)&&
                        (uniformCbvs.count(handleName(call.args[1]))||uniformHeapHandles.count(handleName(call.args[1]))))uniformCbvs.insert(call.result);
                }
                continue;
            }
            if(call.args.size()>=3&&uniformCbvs.count(handleName(call.args[1]))&&value32(call.args[2],row)){
                if(begins(call.name,"@dx.op.cbufferLoadLegacy.")&&op==59&&call.args.size()==3)uniformRecords.emplace(call.result,call);
                else if(begins(call.name,"@dx.op.cbufferLoad.")&&op==58&&call.args.size()==4&&value32(call.args[3],column))
                    uniformScalars.emplace(call.result,call.type);
            }
            if(op==126&&call.name=="@dx.op.bitcastI32toF32"&&call.args.size()==2&&begins(call.args[1],"i32 ")){
                const auto found=uniformScalars.find(call.args[1].substr(4));
                if(found!=uniformScalars.end()&&found->second=="i32")uniformScalars.emplace(call.result,"float");
            }
            continue;
        }
        const auto code=rawCode(doc.lines[i]);const auto equal=code.find(" = ");
        if(equal==std::string_view::npos)continue;
        const auto rhs=code.substr(equal+3);
        if(begins(rhs,"extractvalue ")){
            rawReferences(rhs,[&](std::string_view ref){
                const auto found=uniformRecords.find(std::string(ref));if(found==uniformRecords.end())return;
                std::string result;unsigned lane=0;if(!rawExtract(code,found->second,result,lane)||lane>=4)return;
                const auto suffix=found->second.name.substr(found->second.name.rfind('.')+1);
                const auto type=suffix=="f32"?"float":suffix=="f16"?"half":suffix=="i32"?"i32":suffix=="i16"?"i16":nullptr;
                if(type)uniformScalars.emplace(result,type);
            });
        }else if(begins(rhs,"bitcast ")){
            for(const auto &types:{std::pair{"i32","float"},std::pair{"i16","half"}}){
                const auto start="bitcast "+std::string(types.first)+" ",stop=" to "+std::string(types.second);
                if(!begins(rhs,start))continue;
                const auto to=rhs.find(stop,start.size());if(to==std::string_view::npos)continue;
                const auto found=uniformScalars.find(std::string(rhs.substr(start.size(),to-start.size())));
                if(found!=uniformScalars.end()&&found->second==types.first)uniformScalars.emplace(std::string(trim(code.substr(0,equal))),types.second);
            }
        }
    }
    std::string prefix="asb.input.deriv.";
    while(original.find(prefix)!=std::string_view::npos)prefix+='x';
    std::size_t serial=0;
    std::map<std::string,std::string> cloned;
    std::string prolog;
    bool changed=false;
    for(std::size_t i=insertion+1;i<end;++i){
        RawCall call;std::uint32_t opcode=0;
        if(!rawCall(doc.lines[i],call)||call.result.empty()||!begins(call.name,"@dx.op.unary.")||
            call.args.size()!=2||!value32(call.args[0],opcode)||opcode<83||opcode>86||
            (call.type!="float"&&call.type!="half")||!begins(call.args[1],call.type+" "))continue;
        const auto operand=call.args[1].substr(call.type.size()+1);
        const auto uniform=uniformScalars.find(operand);
        const auto metadata=call.suffix.find(',');
        if(uniform!=uniformScalars.end()&&uniform->second==call.type){
            doc.lines[i]="  "+call.result+" = fsub "+call.type+" "+operand+", "+operand;
            if(metadata!=std::string::npos)doc.lines[i]+=call.suffix.substr(metadata);
            changed=true;continue;
        }
        const auto input=inputs.find(operand);
        if(input==inputs.end()||input->second.call.type!=call.type||input->second.line>=i)continue;
        auto args=call.args;
        if(input->second.line>=insertion){
            auto found=cloned.find(operand);
            if(found==cloned.end()){
                auto name="%"+prefix+"input."+std::to_string(serial++);
                prolog+=rawRender(input->second.call,input->second.call.args,name,true);
                found=cloned.emplace(operand,std::move(name)).first;
            }
            args[1]=call.type+" "+found->second;
        }
        const auto name="%"+prefix+std::to_string(serial++);
        prolog+=rawRender(call,args,name,true);
        doc.lines[i]="  "+call.result+" = select i1 true, "+call.type+" "+name+", "+call.type+" "+name;
        if(metadata!=std::string::npos)doc.lines[i]+=call.suffix.substr(metadata);
        changed=true;
    }
    if(!changed)return false;
    doc.lines[insertion]=prolog+doc.lines[insertion];
    if(original.find("!\"dxbc2dxil ")!=std::string_view::npos&&!normalizeLegacyModule(doc))return false;
    for(const auto &line:doc.lines){variant+=line;variant+='\n';}
    return true;
}

bool legalizeLegacyHalfModule(std::string_view original,std::string &variant)
{
    variant.clear();
    constexpr std::string_view intrinsic="@dx.op.legacyF32ToF16";
    if(original.find(intrinsic)==std::string_view::npos)return false;
    ModuleText doc(original);
    std::string prefix="asb.half.rtz.";
    while(original.find(prefix)!=std::string_view::npos)prefix+="x";
    std::size_t serial=0;
    bool changed=false;
    for(auto &line:doc.lines){
        const auto code=rawCode(line);
        if(code.find(intrinsic)==std::string_view::npos)continue;
        if(begins(code,"declare i32 @dx.op.legacyF32ToF16(")){
            line.clear();continue;
        }
        RawCall call;
        std::uint32_t opcode=0;
        if(!rawCall(line,call)||call.name!=intrinsic||call.type!="i32"||call.result.empty()||
            call.args.size()!=2||!value32(call.args[0],opcode)||opcode!=130||
            !begins(call.args[1],"float "))return false;
        const auto stem="%"+prefix+std::to_string(serial++)+".";
        std::string replacement;
        const auto emit=[&](const char *name,const std::string &expression){
            const auto result=stem+name;
            replacement+="  "+result+" = "+expression+"\n";
            return result;
        };
        const auto bits=emit("bits","bitcast "+call.args[1]+" to i32");
        const auto high=emit("high","lshr i32 "+bits+", 16");
        const auto sign=emit("sign","and i32 "+high+", 32768");
        const auto magnitude=emit("magnitude","and i32 "+bits+", 2147483647");
        const auto exponent=emit("exponent","lshr i32 "+magnitude+", 23");
        const auto mantissa=emit("mantissa","and i32 "+magnitude+", 8388607");
        const auto significand=emit("significand","or i32 "+mantissa+", 8388608");
        const auto unmaskedShift=emit("unmaskedShift","sub i32 126, "+exponent);
        const auto shift=emit("shift","and i32 "+unmaskedShift+", 31");
        const auto subnormal=emit("subnormal","lshr i32 "+significand+", "+shift);
        const auto tiny=emit("tiny","icmp ult i32 "+exponent+", 103");
        const auto small=emit("small","select i1 "+tiny+", i32 0, i32 "+subnormal);
        const auto normalBits=emit("normalBits","lshr i32 "+magnitude+", 13");
        const auto normal=emit("normal","sub i32 "+normalBits+", 114688");
        const auto belowNormal=emit("belowNormal","icmp ult i32 "+exponent+", 113");
        const auto finite=emit("finite","select i1 "+belowNormal+", i32 "+small+", i32 "+normal);
        const auto overflow=emit("overflow","icmp uge i32 "+exponent+", 143");
        const auto saturated=emit("saturated","select i1 "+overflow+", i32 31743, i32 "+finite);
        const auto special=emit("special","icmp eq i32 "+exponent+", 255");
        const auto isInfinity=emit("isInfinity","icmp eq i32 "+mantissa+", 0");
        const auto payload=emit("payload","lshr i32 "+mantissa+", 13");
        const auto nan=emit("nan","or i32 "+payload+", 32256");
        const auto specialValue=emit("specialValue","select i1 "+isInfinity+", i32 31744, i32 "+nan);
        const auto result=emit("result","select i1 "+special+", i32 "+specialValue+", i32 "+saturated);
        replacement+="  "+call.result+" = or i32 "+sign+", "+result+call.suffix;
        line=std::move(replacement);
        changed=true;
    }
    if(!changed)return false;
    if(original.find("!\"dxbc2dxil ")!=std::string_view::npos&&
        original.find("!dx.resources")!=std::string_view::npos&&!normalizeLegacyModule(doc))return false;
    for(const auto &line:doc.lines){variant+=line;variant+='\n';}
    return true;
}

namespace {
struct IntegerFloatOperand {std::string bits,exponent,mantissa,significand,effective,special,zero,nan;};

template<class Emit>
IntegerFloatOperand decodeIntegerFloat(const Emit &emit,const std::string &name,const std::string &bits,
    unsigned width,unsigned fractionBits)
{
    const auto integer=std::string(width==64?"i64":"i32");
    const auto exponentMask=(1ull<<(width-fractionBits-1))-1;
    const auto hiddenBit=1ull<<fractionBits;
    IntegerFloatOperand op{};
    op.bits=bits;
    const auto high=emit(name+".high","lshr "+integer+" "+bits+", "+std::to_string(fractionBits));
    op.exponent=emit(name+".exponent","and "+integer+" "+high+", "+std::to_string(exponentMask));
    op.mantissa=emit(name+".mantissa","and "+integer+" "+bits+", "+std::to_string(hiddenBit-1));
    const auto subnormal=emit(name+".subnormal","icmp eq "+integer+" "+op.exponent+", 0");
    const auto hidden=emit(name+".hidden","or "+integer+" "+op.mantissa+", "+std::to_string(hiddenBit));
    op.significand=emit(name+".significand","select i1 "+subnormal+", "+integer+" "+op.mantissa+", "+integer+" "+hidden);
    op.effective=emit(name+".effective","select i1 "+subnormal+", "+integer+" 1, "+integer+" "+op.exponent);
    op.special=emit(name+".special","icmp eq "+integer+" "+op.exponent+", "+std::to_string(exponentMask));
    op.zero=emit(name+".zero","icmp eq "+integer+" "+op.significand+", 0");
    const auto payload=emit(name+".payload","icmp ne "+integer+" "+op.mantissa+", 0");
    op.nan=emit(name+".nan","and i1 "+op.special+", "+payload);
    return op;
}

struct RoundedFloatMagnitude {std::string bits,zero;};

template<class Emit>
RoundedFloatMagnitude roundIntegerFloat(const Emit &emit,const std::string &grs,const std::string &exponent,
    unsigned width,unsigned fractionBits)
{
    const auto integer=std::string(width==64?"i64":"i32");
    const auto hiddenBit=1ull<<fractionBits;
    const auto mantissaMask=hiddenBit-1;
    const auto roundCarryBit=hiddenBit<<1;
    const auto specialExponent=(1ull<<(width-fractionBits-1))-1;
    const auto infinityBits=specialExponent<<fractionBits;
    const auto truncated=emit("truncated","lshr "+integer+" "+grs+", 3");
    const auto fraction=emit("fraction","and "+integer+" "+grs+", 7");
    const auto beyondHalf=emit("beyondHalf","icmp ugt "+integer+" "+fraction+", 4");
    const auto atHalf=emit("atHalf","icmp eq "+integer+" "+fraction+", 4");
    const auto oddBit=emit("oddBit","and "+integer+" "+truncated+", 1");
    const auto odd=emit("odd","icmp ne "+integer+" "+oddBit+", 0");
    const auto tie=emit("tie","and i1 "+atHalf+", "+odd);
    const auto round=emit("round","or i1 "+beyondHalf+", "+tie);
    const auto roundBit=emit("roundBit","zext i1 "+round+" to "+integer);
    const auto rounded=emit("rounded","add "+integer+" "+truncated+", "+roundBit);
    const auto roundCarry=emit("roundCarry","icmp uge "+integer+" "+rounded+", "+std::to_string(roundCarryBit));
    const auto roundedHalf=emit("roundedHalf","lshr "+integer+" "+rounded+", 1");
    const auto significand=emit("significand","select i1 "+roundCarry+", "+integer+" "+roundedHalf+", "+integer+" "+rounded);
    const auto roundIncrement=emit("roundIncrement","zext i1 "+roundCarry+" to "+integer);
    const auto finalExp=emit("finalExp","add "+integer+" "+exponent+", "+roundIncrement);
    const auto firstExp=emit("firstExp","icmp eq "+integer+" "+finalExp+", 1");
    const auto belowNormal=emit("belowNormal","icmp ult "+integer+" "+significand+", "+std::to_string(hiddenBit));
    const auto subnormal=emit("subnormal","and i1 "+firstExp+", "+belowNormal);
    const auto encodedExp=emit("encodedExp","select i1 "+subnormal+", "+integer+" 0, "+integer+" "+finalExp);
    const auto expBits=emit("expBits","shl "+integer+" "+encodedExp+", "+std::to_string(fractionBits));
    const auto mantissa=emit("mantissa","and "+integer+" "+significand+", "+std::to_string(mantissaMask));
    const auto packed=emit("packed","or "+integer+" "+expBits+", "+mantissa);
    const auto overflow=emit("overflow","icmp uge "+integer+" "+finalExp+", "+std::to_string(specialExponent));
    const auto bounded=emit("bounded","select i1 "+overflow+", "+integer+" "+std::to_string(infinityBits)+", "+integer+" "+packed);
    const auto zero=emit("zero","icmp eq "+integer+" "+significand+", 0");
    const auto finiteMagnitude=emit("finiteMagnitude","select i1 "+zero+", "+integer+" 0, "+integer+" "+bounded);
    return {finiteMagnitude,zero};
}

template<class Emit>
std::string emitIntegerFloatAdd(const Emit &emit,const IntegerFloatOperand &a,const IntegerFloatOperand &b,
    unsigned width,unsigned fractionBits,bool subtract)
{
    const auto integer=std::string(width==64?"i64":"i32");
    const auto signMask=1ull<<(width-1);
    const auto magnitudeMask=signMask-1;
    const auto hiddenBit=1ull<<fractionBits;
    const auto carryBit=hiddenBit<<4;
    const auto specialExponent=(1ull<<(width-fractionBits-1))-1;
    const auto infinityBits=specialExponent<<fractionBits;
    const auto nanBits=infinityBits|(hiddenBit>>1);
    const auto magA=emit("magA","and "+integer+" "+a.bits+", "+std::to_string(magnitudeMask));
    const auto magB=emit("magB","and "+integer+" "+b.bits+", "+std::to_string(magnitudeMask));
    const auto signA=emit("signA","and "+integer+" "+a.bits+", "+std::to_string(signMask));
    auto signB=emit("rawSignB","and "+integer+" "+b.bits+", "+std::to_string(signMask));
    if(subtract)signB=emit("signB","xor "+integer+" "+signB+", "+std::to_string(signMask));
    const auto sameSign=emit("sameSign","icmp eq "+integer+" "+signA+", "+signB);
    const auto aLarger=emit("aLarger","icmp uge "+integer+" "+magA+", "+magB);
    const auto sign=emit("sign","select i1 "+aLarger+", "+integer+" "+signA+", "+integer+" "+signB);
    const auto bigExp=emit("bigExp","select i1 "+aLarger+", "+integer+" "+a.effective+", "+integer+" "+b.effective);
    const auto smallExp=emit("smallExp","select i1 "+aLarger+", "+integer+" "+b.effective+", "+integer+" "+a.effective);
    const auto bigSig=emit("bigSig","select i1 "+aLarger+", "+integer+" "+a.significand+", "+integer+" "+b.significand);
    const auto smallSig=emit("smallSig","select i1 "+aLarger+", "+integer+" "+b.significand+", "+integer+" "+a.significand);
    const auto big=emit("big","shl "+integer+" "+bigSig+", 3");
    const auto small=emit("small","shl "+integer+" "+smallSig+", 3");
    const auto distance=emit("distance","sub "+integer+" "+bigExp+", "+smallExp);
    const auto far=emit("far","icmp uge "+integer+" "+distance+", "+std::to_string(width));
    const auto shift=emit("shift","select i1 "+far+", "+integer+" "+std::to_string(width-1)+", "+integer+" "+distance);
    const auto shifted=emit("shifted","lshr "+integer+" "+small+", "+shift);
    const auto maskTop=emit("maskTop","shl "+integer+" 1, "+shift);
    const auto mask=emit("mask","sub "+integer+" "+maskTop+", 1");
    const auto lost=emit("lost","and "+integer+" "+small+", "+mask);
    const auto sticky=emit("sticky","icmp ne "+integer+" "+lost+", 0");
    const auto stickyBit=emit("stickyBit","zext i1 "+sticky+" to "+integer);
    const auto aligned=emit("aligned","or "+integer+" "+shifted+", "+stickyBit);
    const auto sum=emit("sum","add "+integer+" "+big+", "+aligned);
    const auto diff=emit("diff","sub "+integer+" "+big+", "+aligned);
    const auto combined=emit("combined","select i1 "+sameSign+", "+integer+" "+sum+", "+integer+" "+diff);
    const auto carry=emit("carry","icmp uge "+integer+" "+combined+", "+std::to_string(carryBit));
    const auto half=emit("half","lshr "+integer+" "+combined+", 1");
    const auto low=emit("low","and "+integer+" "+combined+", 1");
    const auto jammed=emit("jammed","or "+integer+" "+half+", "+low);
    const auto carried=emit("carried","select i1 "+carry+", "+integer+" "+jammed+", "+integer+" "+combined);
    const auto increment=emit("increment","zext i1 "+carry+" to "+integer);
    const auto exponent=emit("exponent","add "+integer+" "+bigExp+", "+increment);
    auto probe=carried;std::string lead="0";
    for(unsigned step=width/2;step;step/=2){
        const auto suffix=std::to_string(step);
        const auto found=emit("lead.test"+suffix,"icmp uge "+integer+" "+probe+", "+std::to_string(1ull<<step));
        const auto move=emit("lead.move"+suffix,"select i1 "+found+", "+integer+" "+suffix+", "+integer+" 0");
        probe=emit("lead.probe"+suffix,"lshr "+integer+" "+probe+", "+move);
        lead=emit("lead.sum"+suffix,"add "+integer+" "+lead+", "+move);
    }
    const auto desired=emit("desired","sub "+integer+" "+std::to_string(fractionBits+3)+", "+lead);
    const auto budget=emit("budget","sub "+integer+" "+exponent+", 1");
    const auto limit=emit("limit","icmp ult "+integer+" "+desired+", "+budget);
    const auto left=emit("left","select i1 "+limit+", "+integer+" "+desired+", "+integer+" "+budget);
    const auto normalized=emit("normalized","shl "+integer+" "+carried+", "+left);
    const auto normalizedExp=emit("normalizedExp","sub "+integer+" "+exponent+", "+left);
    const auto rounded=roundIntegerFloat(emit,normalized,normalizedExp,width,fractionBits);
    const auto &finiteMagnitude=rounded.bits;
    const auto &zero=rounded.zero;
    const auto opposite=emit("opposite","xor i1 "+sameSign+", true");
    const auto canceled=emit("canceled","and i1 "+zero+", "+opposite);
    const auto finiteSign=emit("finiteSign","select i1 "+canceled+", "+integer+" 0, "+integer+" "+sign);
    const auto finite=emit("finite","or "+integer+" "+finiteSign+", "+finiteMagnitude);
    const auto special=emit("special","or i1 "+a.special+", "+b.special);
    const auto bothSpecial=emit("bothSpecial","and i1 "+a.special+", "+b.special);
    const auto invalid=emit("invalid","and i1 "+bothSpecial+", "+opposite);
    const auto nanInput=emit("nanInput","or i1 "+a.nan+", "+b.nan);
    const auto nan=emit("nan","or i1 "+nanInput+", "+invalid);
    const auto specialSign=emit("specialSign","select i1 "+a.special+", "+integer+" "+signA+", "+integer+" "+signB);
    const auto infinity=emit("infinity","or "+integer+" "+specialSign+", "+std::to_string(infinityBits));
    const auto specialBits=emit("specialBits","select i1 "+nan+", "+integer+" "+std::to_string(nanBits)+", "+integer+" "+infinity);
    const auto bits=emit("bits","select i1 "+special+", "+integer+" "+specialBits+", "+integer+" "+finite);
    return bits;
}
}

static constexpr std::string_view preserveFloatDenorms="\"fp32-denorm-mode\"=\"preserve\"";

static std::set<std::string> preservedFloatAttributes(const ModuleText &doc)
{
    std::set<std::string> attributes;
    for(const auto &line:doc.lines){
        const auto code=rawCode(line);
        if(!begins(code,"attributes #")||code.find(preserveFloatDenorms)==std::string_view::npos)continue;
        const auto end=code.find(" = ");
        if(end!=std::string_view::npos)attributes.emplace(code.substr(11,end-11));
    }
    return attributes;
}

static bool preservedFloatFunction(std::string_view code,const std::set<std::string> &attributes)
{
    if(code.find(preserveFloatDenorms)!=std::string_view::npos)return true;
    const auto at=code.rfind(" #");
    if(at==std::string_view::npos)return false;
    auto tag=code.substr(at+1);const auto end=tag.find_first_of(" \t{");
    return attributes.count(std::string(tag.substr(0,end)))!=0;
}

static bool markPreservedArithmeticInt64(ModuleText &doc)
{
    Fields entries,entry,props;
    if(!doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entries[0],entry)||entry.size()!=5||
        (entry[4]!="null"&&!doc.get(entry[4],props))||props.size()%2)return false;
    constexpr std::uint64_t int64Ops=1ull<<20;
    bool found=false;
    for(std::size_t i=0;i<props.size();i+=2){
        std::uint32_t tag=0;if(!value32(props[i],tag))return false;
        if(!tag){
            std::uint64_t flags=0;if(found||!value64(props[i+1],flags))return false;
            props[i+1]="i64 "+std::to_string(flags|int64Ops);found=true;
        }
    }
    if(!found){props.emplace_back("i32 0");props.emplace_back("i64 "+std::to_string(int64Ops));}
    if(entry[4]=="null"){entry[4]=doc.add(props);doc.set(entries[0],entry);}
    else doc.set(entry[4],props);
    return true;
}

bool legalizePreservedArithmeticModule(std::string_view original,std::string &variant,bool &multiply,bool &add)
{
    variant.clear();multiply=add=false;
    if(original.find(preserveFloatDenorms)==std::string_view::npos||(original.find("fmul ")==std::string_view::npos&&
        original.find("fadd ")==std::string_view::npos&&original.find("fsub ")==std::string_view::npos))return false;
    ModuleText doc(original);
    const auto preservedAttributes=preservedFloatAttributes(doc);
    std::string prefix="asb.fp32.mul.";
    while(original.find(prefix)!=std::string_view::npos)prefix+="x";
    std::string addPrefix="asb.fp32.add.";
    while(original.find(addPrefix)!=std::string_view::npos)addPrefix+="x";
    std::size_t serial=0;
    bool inPreservedFunction=false;
    for(auto &line:doc.lines){
        const auto code=rawCode(line);
        if(begins(code,"define ")){
            inPreservedFunction=preservedFloatFunction(code,preservedAttributes);
            continue;
        }
        if(code=="}"){inPreservedFunction=false;continue;}
        if(!inPreservedFunction)continue;
        auto equal=code.find(" = fmul ");
        const bool isMultiply=equal!=std::string_view::npos;
        bool subtract=false;
        if(!isMultiply){
            equal=code.find(" = fadd ");
            if(equal==std::string_view::npos){equal=code.find(" = fsub ");subtract=equal!=std::string_view::npos;}
        }
        if(equal==std::string_view::npos)continue;
        auto operands=code.substr(equal+8);
        const auto type=operands.find("float ");
        if(type==std::string_view::npos||operands.substr(0,type).find('<')!=std::string_view::npos)continue;
        Fields fields;
        if(!tuple("!{"+std::string(operands.substr(type+6))+"}",fields)||fields.size()<2)return false;
        for(std::size_t i=2;i<fields.size();++i)if(!begins(fields[i],"!"))return false;
        const auto result=std::string(trim(code.substr(0,equal)));
        if(result.empty()||result.front()!='%')return false;
        const auto stem="%"+(isMultiply?prefix:addPrefix)+std::to_string(serial++)+".";
        std::string replacement;
        const auto emit=[&](const std::string &name,const std::string &expression){
            const auto value=stem+name;
            replacement+="  "+value+" = "+expression+"\n";
            return value;
        };
        const auto a=decodeIntegerFloat(emit,"a",emit("a.bits","bitcast float "+fields[0]+" to i32"),32,23);
        const auto b=decodeIntegerFloat(emit,"b",emit("b.bits","bitcast float "+fields[1]+" to i32"),32,23);
        if(!isMultiply){
            const auto bits=emitIntegerFloatAdd(emit,a,b,32,23,subtract);
            replacement+="  "+result+" = bitcast i32 "+bits+" to float";
            for(std::size_t i=2;i<fields.size();++i)replacement+=", "+fields[i];
            line=std::move(replacement);add=true;continue;
        }
        const auto signs=emit("signs","xor i32 "+a.bits+", "+b.bits);
        const auto sign=emit("sign","and i32 "+signs+", -2147483648");
        const auto wideA=emit("wideA","zext i32 "+a.significand+" to i64");
        const auto wideB=emit("wideB","zext i32 "+b.significand+" to i64");
        const auto product=emit("product","mul i64 "+wideA+", "+wideB);
        const auto highWide=emit("highWide","lshr i64 "+product+", 32");
        const auto high=emit("high","trunc i64 "+highWide+" to i32");
        const auto low=emit("low","trunc i64 "+product+" to i32");
        const auto highSet=emit("highSet","icmp ne i32 "+high+", 0");
        auto probe=emit("probe","select i1 "+highSet+", i32 "+high+", i32 "+low);
        auto lead=emit("lead","select i1 "+highSet+", i32 32, i32 0");
        for(const unsigned step:{16u,8u,4u,2u,1u}){
            const auto suffix=std::to_string(step);
            const auto found=emit("lead.test"+suffix,"icmp uge i32 "+probe+", "+std::to_string(1u<<step));
            const auto move=emit("lead.move"+suffix,"select i1 "+found+", i32 "+suffix+", i32 0");
            probe=emit("lead.probe"+suffix,"lshr i32 "+probe+", "+move);
            lead=emit("lead.sum"+suffix,"add i32 "+lead+", "+move);
        }
        const auto sum=emit("exponentSum","add i32 "+a.effective+", "+b.effective);
        const auto leading=emit("leadingExponent","add i32 "+lead+", "+sum);
        const auto exponent=emit("exponent","sub i32 "+leading+", 173");
        const auto normal=emit("normal","icmp sgt i32 "+exponent+", 0");
        const auto normalShift=emit("normalShift","sub i32 "+lead+", 23");
        const auto subnormalShift=emit("subnormalShift","sub i32 151, "+sum);
        const auto shift=emit("shift","select i1 "+normal+", i32 "+normalShift+", i32 "+subnormalShift);
        const auto right=emit("right","icmp sgt i32 "+shift+", 0");
        const auto rightMasked=emit("rightMasked","and i32 "+shift+", 63");
        const auto rightWide=emit("rightWide","zext i32 "+rightMasked+" to i64");
        const auto quotient=emit("quotient","lshr i64 "+product+", "+rightWide);
        const auto limit=emit("limit","shl i64 1, "+rightWide);
        const auto mask=emit("mask","sub i64 "+limit+", 1");
        const auto remainder=emit("remainder","and i64 "+product+", "+mask);
        const auto halfOffset=emit("halfOffset","sub i32 "+rightMasked+", 1");
        const auto halfMasked=emit("halfMasked","and i32 "+halfOffset+", 63");
        const auto halfWide=emit("halfWide","zext i32 "+halfMasked+" to i64");
        const auto halfway=emit("halfway","shl i64 1, "+halfWide);
        const auto above=emit("above","icmp ugt i64 "+remainder+", "+halfway);
        const auto tie=emit("tie","icmp eq i64 "+remainder+", "+halfway);
        const auto parity=emit("parity","and i64 "+quotient+", 1");
        const auto odd=emit("odd","icmp ne i64 "+parity+", 0");
        const auto tieOdd=emit("tieOdd","and i1 "+tie+", "+odd);
        const auto roundUp=emit("roundUp","or i1 "+above+", "+tieOdd);
        const auto increment=emit("increment","zext i1 "+roundUp+" to i64");
        const auto rounded=emit("rounded","add i64 "+quotient+", "+increment);
        const auto rightTooLarge=emit("rightTooLarge","icmp sge i32 "+shift+", 64");
        const auto roundedRight=emit("roundedRight","select i1 "+rightTooLarge+", i64 0, i64 "+rounded);
        const auto leftOffset=emit("leftOffset","sub i32 0, "+shift);
        const auto leftMasked=emit("leftMasked","and i32 "+leftOffset+", 63");
        const auto leftWide=emit("leftWide","zext i32 "+leftMasked+" to i64");
        const auto shiftedLeft=emit("shiftedLeft","shl i64 "+product+", "+leftWide);
        const auto shifted=emit("shifted","select i1 "+right+", i64 "+roundedRight+", i64 "+shiftedLeft);
        const auto significand=emit("significand","trunc i64 "+shifted+" to i32");
        const auto carry=emit("carry","icmp uge i32 "+significand+", 16777216");
        const auto carried=emit("carried","lshr i32 "+significand+", 1");
        const auto normalized=emit("normalized","select i1 "+carry+", i32 "+carried+", i32 "+significand);
        const auto mantissa=emit("mantissa","and i32 "+normalized+", 8388607");
        const auto exponentIncrement=emit("exponentIncrement","zext i1 "+carry+" to i32");
        const auto finalExponent=emit("finalExponent","add i32 "+exponent+", "+exponentIncrement);
        const auto exponentBits=emit("exponentBits","shl i32 "+finalExponent+", 23");
        const auto normalBits=emit("normalBits","or i32 "+exponentBits+", "+mantissa);
        const auto overflow=emit("overflow","icmp sge i32 "+finalExponent+", 255");
        const auto bounded=emit("bounded","select i1 "+overflow+", i32 2139095040, i32 "+normalBits);
        const auto finite=emit("finite","select i1 "+normal+", i32 "+bounded+", i32 "+significand);
        const auto productZero=emit("productZero","icmp eq i64 "+product+", 0");
        const auto finiteBits=emit("finiteBits","select i1 "+productZero+", i32 0, i32 "+finite);
        const auto special=emit("special","or i1 "+a.special+", "+b.special);
        const auto nanInput=emit("nanInput","or i1 "+a.nan+", "+b.nan);
        const auto zeroA=emit("zeroA","and i1 "+a.zero+", "+b.special);
        const auto zeroB=emit("zeroB","and i1 "+b.zero+", "+a.special);
        const auto invalid=emit("invalid","or i1 "+zeroA+", "+zeroB);
        const auto nan=emit("nan","or i1 "+nanInput+", "+invalid);
        const auto specialBits=emit("specialBits","select i1 "+nan+", i32 2143289344, i32 2139095040");
        const auto magnitude=emit("magnitude","select i1 "+special+", i32 "+specialBits+", i32 "+finiteBits);
        const auto bits=emit("bits","or i32 "+sign+", "+magnitude);
        replacement+="  "+result+" = bitcast i32 "+bits+" to float";
        for(std::size_t i=2;i<fields.size();++i)replacement+=", "+fields[i];
        line=std::move(replacement);multiply=true;
    }
    if(!multiply&&!add)return false;
    if(multiply&&!markPreservedArithmeticInt64(doc))return false;
    for(const auto &line:doc.lines){variant+=line;variant+='\n';}
    return true;
}

namespace {
struct WideInteger {std::string lo,hi;};
struct WideFloatMagnitude {WideInteger bits;std::string exponent,zero;};

template<class Emit>
auto integerEmitter(const Emit &emit,const std::string &prefix)
{
    return [&emit,prefix](const std::string &name,const std::string &expression){return emit(prefix+name,expression);};
}

template<class Emit>
std::string leadingIntegerBit(const Emit &emit,const std::string &source)
{
    auto probe=source;std::string lead="0";
    for(unsigned step:{32u,16u,8u,4u,2u,1u}){
        const auto suffix=std::to_string(step);
        const auto found=emit("test"+suffix,"icmp uge i64 "+probe+", "+std::to_string(1ull<<step));
        const auto shift=emit("shift"+suffix,"select i1 "+found+", i64 "+suffix+", i64 0");
        probe=emit("probe"+suffix,"lshr i64 "+probe+", "+shift);
        lead=emit("lead"+suffix,"add i64 "+lead+", "+shift);
    }
    return lead;
}

template<class Emit>
WideInteger multiplyWide(const Emit &emit,const std::string &a,const std::string &b)
{
    const auto a0=emit("a0","and i64 "+a+", 4294967295");
    const auto a1=emit("a1","lshr i64 "+a+", 32");
    const auto b0=emit("b0","and i64 "+b+", 4294967295");
    const auto b1=emit("b1","lshr i64 "+b+", 32");
    const auto p0=emit("p0","mul i64 "+a0+", "+b0);
    const auto p1=emit("p1","mul i64 "+a0+", "+b1);
    const auto p2=emit("p2","mul i64 "+a1+", "+b0);
    const auto p3=emit("p3","mul i64 "+a1+", "+b1);
    const auto p0h=emit("p0h","lshr i64 "+p0+", 32");
    const auto p1l=emit("p1l","and i64 "+p1+", 4294967295");
    const auto p2l=emit("p2l","and i64 "+p2+", 4294967295");
    const auto mid0=emit("mid0","add i64 "+p0h+", "+p1l);
    const auto mid=emit("mid","add i64 "+mid0+", "+p2l);
    const auto p0l=emit("p0l","and i64 "+p0+", 4294967295");
    const auto midLow=emit("midLow","shl i64 "+mid+", 32");
    const auto lo=emit("lo","or i64 "+p0l+", "+midLow);
    const auto midHigh=emit("midHigh","lshr i64 "+mid+", 32");
    const auto p1h=emit("p1h","lshr i64 "+p1+", 32");
    const auto p2h=emit("p2h","lshr i64 "+p2+", 32");
    const auto hi0=emit("hi0","add i64 "+p3+", "+midHigh);
    const auto hi1=emit("hi1","add i64 "+hi0+", "+p1h);
    const auto hi=emit("hi","add i64 "+hi1+", "+p2h);
    return {lo,hi};
}

template<class Emit>
WideInteger shiftWideLeft(const Emit &emit,const WideInteger &bits,const std::string &distance)
{
    const auto small=emit("small","icmp ult i64 "+distance+", 64");
    const auto shift=emit("shift","and i64 "+distance+", 63");
    const auto shiftZero=emit("shiftZero","icmp eq i64 "+shift+", 0");
    const auto inverseRaw=emit("inverseRaw","sub i64 64, "+shift);
    const auto inverse=emit("inverse","and i64 "+inverseRaw+", 63");
    const auto crossRaw=emit("crossRaw","lshr i64 "+bits.lo+", "+inverse);
    const auto cross=emit("cross","select i1 "+shiftZero+", i64 0, i64 "+crossRaw);
    const auto low=emit("low","shl i64 "+bits.lo+", "+shift);
    const auto high=emit("high","shl i64 "+bits.hi+", "+shift);
    const auto joined=emit("joined","or i64 "+high+", "+cross);
    return {emit("lo","select i1 "+small+", i64 "+low+", i64 0"),
            emit("hi","select i1 "+small+", i64 "+joined+", i64 "+low)};
}

template<class Emit>
WideInteger shiftWideRightJam(const Emit &emit,const WideInteger &bits,const std::string &distance)
{
    const auto small=emit("small","icmp ult i64 "+distance+", 64");
    const auto far=emit("far","icmp uge i64 "+distance+", 128");
    const auto shift=emit("shift","and i64 "+distance+", 63");
    const auto shiftZero=emit("shiftZero","icmp eq i64 "+shift+", 0");
    const auto inverseRaw=emit("inverseRaw","sub i64 64, "+shift);
    const auto inverse=emit("inverse","and i64 "+inverseRaw+", 63");
    const auto crossRaw=emit("crossRaw","shl i64 "+bits.hi+", "+inverse);
    const auto cross=emit("cross","select i1 "+shiftZero+", i64 0, i64 "+crossRaw);
    const auto low=emit("low","lshr i64 "+bits.lo+", "+shift);
    const auto high=emit("high","lshr i64 "+bits.hi+", "+shift);
    const auto joined=emit("joined","or i64 "+low+", "+cross);
    const auto maskTop=emit("maskTop","shl i64 1, "+shift);
    const auto mask=emit("mask","sub i64 "+maskTop+", 1");
    const auto lowLost=emit("lowLost","and i64 "+bits.lo+", "+mask);
    const auto highLost=emit("highLost","and i64 "+bits.hi+", "+mask);
    const auto largeLost=emit("largeLost","or i64 "+bits.lo+", "+highLost);
    const auto lostNear=emit("lostNear","select i1 "+small+", i64 "+lowLost+", i64 "+largeLost);
    const auto any=emit("any","or i64 "+bits.lo+", "+bits.hi);
    const auto lost=emit("lost","select i1 "+far+", i64 "+any+", i64 "+lostNear);
    const auto sticky=emit("sticky","icmp ne i64 "+lost+", 0");
    const auto stickyBit=emit("stickyBit","zext i1 "+sticky+" to i64");
    const auto nearLo=emit("nearLo","select i1 "+small+", i64 "+joined+", i64 "+high);
    const auto nearHi=emit("nearHi","select i1 "+small+", i64 "+high+", i64 0");
    const auto boundedLo=emit("boundedLo","select i1 "+far+", i64 0, i64 "+nearLo);
    return {emit("lo","or i64 "+boundedLo+", "+stickyBit),
            emit("hi","select i1 "+far+", i64 0, i64 "+nearHi)};
}

template<class Emit>
WideFloatMagnitude normalizeWideFloat(const Emit &emit,const WideInteger &bits,const std::string &baseExponent)
{
    const auto hiSet=emit("hiSet","icmp ne i64 "+bits.hi+", 0");
    const auto preferred=emit("preferred","select i1 "+hiSet+", i64 "+bits.hi+", i64 "+bits.lo);
    const auto lead=leadingIntegerBit(integerEmitter(emit,"leading."),preferred);
    const auto highOffset=emit("highOffset","select i1 "+hiSet+", i64 64, i64 0");
    const auto index=emit("index","add i64 "+lead+", "+highOffset);
    const auto exponent=emit("exponent","add i64 "+baseExponent+", "+index);
    const auto combined=emit("combined","or i64 "+bits.lo+", "+bits.hi);
    const auto zero=emit("zero","icmp eq i64 "+combined+", 0");
    const auto carry=emit("carry","icmp eq i64 "+index+", 127");
    const auto left=emit("left","sub i64 126, "+index);
    const auto safeLeft=emit("safeLeft","select i1 "+carry+", i64 0, i64 "+left);
    const auto shifted=shiftWideLeft(integerEmitter(emit,"left."),bits,safeLeft);
    const auto carried=shiftWideRightJam(integerEmitter(emit,"right."),bits,"1");
    return {{emit("lo","select i1 "+carry+", i64 "+carried.lo+", i64 "+shifted.lo),
             emit("hi","select i1 "+carry+", i64 "+carried.hi+", i64 "+shifted.hi)},exponent,zero};
}

template<class Emit>
RoundedFloatMagnitude roundWideFloat(const Emit &emit,const WideFloatMagnitude &value,unsigned width=64)
{
    const auto bias=width==64?1023:127;
    const auto fraction=width==64?52u:23u;
    const auto minimum=std::to_string(1-bias);
    const auto underflow=emit("underflow","icmp slt i64 "+value.exponent+", "+minimum);
    const auto deficitRaw=emit("deficitRaw","sub i64 "+minimum+", "+value.exponent);
    const auto deficit=emit("deficit","select i1 "+underflow+", i64 "+deficitRaw+", i64 0");
    const auto distance=emit("distance","add i64 "+deficit+", "+std::to_string(126-fraction-3));
    const auto grs=shiftWideRightJam(integerEmitter(emit,"shift."),value.bits,distance);
    const auto rawExponent=emit("rawExponent","add i64 "+value.exponent+", "+std::to_string(bias));
    auto exponent=emit("exponent","select i1 "+underflow+", i64 1, i64 "+rawExponent);
    auto significand=grs.lo;
    if(width==32){
        significand=emit("significand32","trunc i64 "+significand+" to i32");
        exponent=emit("exponent32","trunc i64 "+exponent+" to i32");
    }
    return roundIntegerFloat(integerEmitter(emit,"round."),significand,exponent,width,fraction);
}

template<class Emit>
std::string emitWideFloatProduct(const Emit &emit,const IntegerFloatOperand &a,const IntegerFloatOperand &b,
    const IntegerFloatOperand *addend,unsigned width=64)
{
    const auto productSignBits=emit("productSignBits","xor i64 "+a.bits+", "+b.bits);
    auto sign=emit("productSign","and i64 "+productSignBits+", 9223372036854775808");
    const auto product=multiplyWide(integerEmitter(emit,"product."),a.significand,b.significand);
    const auto exponentSum=emit("exponentSum","add i64 "+a.effective+", "+b.effective);
    const auto productBase=emit("productBase","sub i64 "+exponentSum+", 2150");
    auto value=normalizeWideFloat(integerEmitter(emit,"productNormalize."),product,productBase);
    const auto nanAB=emit("nanAB","or i1 "+a.nan+", "+b.nan);
    const auto invalidA=emit("invalidA","and i1 "+a.special+", "+b.zero);
    const auto invalidB=emit("invalidB","and i1 "+b.special+", "+a.zero);
    const auto invalidProduct=emit("invalidProduct","or i1 "+invalidA+", "+invalidB);
    auto nan=emit("productNaN","or i1 "+nanAB+", "+invalidProduct);
    const auto productSpecial=emit("productSpecial","or i1 "+a.special+", "+b.special);
    auto special=productSpecial;
    auto specialSign=sign;
    if(addend){
        const auto &c=*addend;
        const auto cSign=emit("cSign","and i64 "+c.bits+", 9223372036854775808");
        const auto cBase=emit("cBase","sub i64 "+c.effective+", 1075");
        const auto cv=normalizeWideFloat(integerEmitter(emit,"addend."),{c.significand,"0"},cBase);
        const auto expGreater=emit("expGreater","icmp sgt i64 "+value.exponent+", "+cv.exponent);
        const auto expEqual=emit("expEqual","icmp eq i64 "+value.exponent+", "+cv.exponent);
        const auto hiGreater=emit("hiGreater","icmp ugt i64 "+value.bits.hi+", "+cv.bits.hi);
        const auto hiEqual=emit("hiEqual","icmp eq i64 "+value.bits.hi+", "+cv.bits.hi);
        const auto loGreater=emit("loGreater","icmp uge i64 "+value.bits.lo+", "+cv.bits.lo);
        const auto loWins=emit("loWins","and i1 "+hiEqual+", "+loGreater);
        const auto sigGreater=emit("sigGreater","or i1 "+hiGreater+", "+loWins);
        const auto tieGreater=emit("tieGreater","and i1 "+expEqual+", "+sigGreater);
        const auto expWins=emit("expWins","or i1 "+expGreater+", "+tieGreater);
        const auto productNonzero=emit("productNonzero","xor i1 "+value.zero+", true");
        const auto productWins=emit("productWins","and i1 "+productNonzero+", "+expWins);
        const auto larger=emit("larger","or i1 "+cv.zero+", "+productWins);
        const auto choose=[&](const std::string &name,const std::string &aValue,const std::string &bValue){
            return emit(name,"select i1 "+larger+", i64 "+aValue+", i64 "+bValue);
        };
        const auto bigExp=choose("bigExp",value.exponent,cv.exponent),smallExp=choose("smallExp",cv.exponent,value.exponent);
        const WideInteger big{choose("bigLo",value.bits.lo,cv.bits.lo),choose("bigHi",value.bits.hi,cv.bits.hi)};
        const WideInteger small{choose("smallLo",cv.bits.lo,value.bits.lo),choose("smallHi",cv.bits.hi,value.bits.hi)};
        const auto smallZero=emit("smallZero","select i1 "+larger+", i1 "+cv.zero+", i1 "+value.zero);
        const auto distanceRaw=emit("distanceRaw","sub i64 "+bigExp+", "+smallExp);
        const auto distance=emit("distance","select i1 "+smallZero+", i64 0, i64 "+distanceRaw);
        const auto aligned=shiftWideRightJam(integerEmitter(emit,"align."),small,distance);
        const auto sameSign=emit("sameSign","icmp eq i64 "+sign+", "+cSign);
        const auto sumLo=emit("sumLo","add i64 "+big.lo+", "+aligned.lo);
        const auto carry=emit("carry","icmp ult i64 "+sumLo+", "+big.lo);
        const auto carryBit=emit("carryBit","zext i1 "+carry+" to i64");
        const auto sumHiRaw=emit("sumHiRaw","add i64 "+big.hi+", "+aligned.hi);
        const auto sumHi=emit("sumHi","add i64 "+sumHiRaw+", "+carryBit);
        const auto diffLo=emit("diffLo","sub i64 "+big.lo+", "+aligned.lo);
        const auto borrow=emit("borrow","icmp ult i64 "+big.lo+", "+aligned.lo);
        const auto borrowBit=emit("borrowBit","zext i1 "+borrow+" to i64");
        const auto diffHiRaw=emit("diffHiRaw","sub i64 "+big.hi+", "+aligned.hi);
        const auto diffHi=emit("diffHi","sub i64 "+diffHiRaw+", "+borrowBit);
        const WideInteger combined{emit("combinedLo","select i1 "+sameSign+", i64 "+sumLo+", i64 "+diffLo),
                                   emit("combinedHi","select i1 "+sameSign+", i64 "+sumHi+", i64 "+diffHi)};
        const auto combinedBase=emit("combinedBase","sub i64 "+bigExp+", 126");
        value=normalizeWideFloat(integerEmitter(emit,"combined."),combined,combinedBase);
        const auto chosenSign=choose("chosenSign",sign,cSign);
        const auto opposite=emit("opposite","xor i1 "+sameSign+", true");
        const auto canceled=emit("canceled","and i1 "+value.zero+", "+opposite);
        sign=emit("sumSign","select i1 "+canceled+", i64 0, i64 "+chosenSign);
        const auto bothSpecial=emit("bothSpecial","and i1 "+productSpecial+", "+c.special);
        const auto invalidSum=emit("invalidSum","and i1 "+bothSpecial+", "+opposite);
        const auto sumNaN=emit("sumNaN","or i1 "+c.nan+", "+invalidSum);
        nan=emit("combinedNaN","or i1 "+nan+", "+sumNaN);
        special=emit("combinedSpecial","or i1 "+productSpecial+", "+c.special);
        specialSign=emit("specialSign","select i1 "+productSpecial+", i64 "+specialSign+", i64 "+cSign);
    }
    const auto rounded=roundWideFloat(integerEmitter(emit,"pack."),value,width);
    const auto integer=std::string(width==64?"i64":"i32");
    if(width==32){
        sign=emit("sign32","trunc i64 "+emit("signWide32","lshr i64 "+sign+", 32")+" to i32");
        specialSign=emit("specialSign32","trunc i64 "+emit("specialSignWide32","lshr i64 "+specialSign+", 32")+" to i32");
    }
    const auto finite=emit("finite","or "+integer+" "+sign+", "+rounded.bits);
    const auto infinity=emit("infinity","or "+integer+" "+specialSign+", "+std::to_string(width==64?UINT64_C(9218868437227405312):UINT64_C(2139095040)));
    const auto specialBits=emit("specialBits","select i1 "+nan+", "+integer+" "+std::to_string(width==64?UINT64_C(9221120237041090560):UINT64_C(2143289344))+", "+integer+" "+infinity);
    return emit("bits","select i1 "+special+", "+integer+" "+specialBits+", "+integer+" "+finite);
}

template<class Emit>
std::string emitWideFloatDivision(const Emit &emit,const IntegerFloatOperand &a,const IntegerFloatOperand &b,unsigned width=64)
{
    const auto bias=width==64?1023:127;
    const auto fraction=width==64?52u:23u;
    const auto integer=std::string(width==64?"i64":"i32");
    const auto leadA=leadingIntegerBit(integerEmitter(emit,"aLead."),a.significand);
    const auto leadB=leadingIntegerBit(integerEmitter(emit,"bLead."),b.significand);
    const auto shiftA=emit("shiftA","sub i64 52, "+leadA);
    const auto shiftB=emit("shiftB","sub i64 52, "+leadB);
    const auto sigA=emit("sigA","shl i64 "+a.significand+", "+shiftA);
    const auto sigB=emit("sigB","shl i64 "+b.significand+", "+shiftB);
    const auto expA=emit("expA","sub i64 "+a.effective+", "+shiftA);
    const auto expB=emit("expB","sub i64 "+b.effective+", "+shiftB);
    const auto less=emit("less","icmp ult i64 "+sigA+", "+sigB);
    const auto doubled=emit("doubled","shl i64 "+sigA+", 1");
    const auto dividend=emit("dividend","select i1 "+less+", i64 "+doubled+", i64 "+sigA);
    const auto exponentRaw=emit("exponentRaw","sub i64 "+expA+", "+expB);
    const auto decrement=emit("decrement","zext i1 "+less+" to i64");
    const auto exponent=emit("exponent","sub i64 "+exponentRaw+", "+decrement);
    auto remainder=emit("remainder","sub i64 "+dividend+", "+sigB);
    std::string quotient="1";
    for(unsigned bit=0;bit<fraction+3;++bit){
        const auto part=std::to_string(bit);
        const auto shifted=emit("rShift"+part,"shl i64 "+remainder+", 1");
        const auto subtract=emit("rSubtract"+part,"icmp uge i64 "+shifted+", "+sigB);
        const auto difference=emit("rDifference"+part,"sub i64 "+shifted+", "+sigB);
        remainder=emit("rNext"+part,"select i1 "+subtract+", i64 "+difference+", i64 "+shifted);
        const auto qShift=emit("qShift"+part,"shl i64 "+quotient+", 1");
        const auto qBit=emit("qBit"+part,"zext i1 "+subtract+" to i64");
        quotient=emit("qNext"+part,"or i64 "+qShift+", "+qBit);
    }
    const auto remainderNonzero=emit("remainderNonzero","icmp ne i64 "+remainder+", 0");
    const auto sticky=emit("sticky","zext i1 "+remainderNonzero+" to i64");
    const auto grs=emit("grs","or i64 "+quotient+", "+sticky);
    const auto minimum=std::to_string(1-bias);
    const auto underflow=emit("underflow","icmp slt i64 "+exponent+", "+minimum);
    const auto deficitRaw=emit("deficitRaw","sub i64 "+minimum+", "+exponent);
    const auto deficit=emit("deficit","select i1 "+underflow+", i64 "+deficitRaw+", i64 0");
    const auto adjusted=shiftWideRightJam(integerEmitter(emit,"subnormal."),{grs,"0"},deficit);
    const auto biased=emit("biased","add i64 "+exponent+", "+std::to_string(bias));
    auto effective=emit("effective","select i1 "+underflow+", i64 1, i64 "+biased);
    auto significand=adjusted.lo;
    if(width==32){
        significand=emit("significand32","trunc i64 "+significand+" to i32");
        effective=emit("effective32","trunc i64 "+effective+" to i32");
    }
    const auto rounded=roundIntegerFloat(integerEmitter(emit,"pack."),significand,effective,width,fraction);
    const auto signs=emit("signs","xor i64 "+a.bits+", "+b.bits);
    auto sign=emit("sign","and i64 "+signs+", 9223372036854775808");
    if(width==32)sign=emit("sign32","trunc i64 "+emit("signWide32","lshr i64 "+sign+", 32")+" to i32");
    const auto nanInput=emit("nanInput","or i1 "+a.nan+", "+b.nan);
    const auto bothZero=emit("bothZero","and i1 "+a.zero+", "+b.zero);
    const auto bothSpecial=emit("bothSpecial","and i1 "+a.special+", "+b.special);
    const auto invalid=emit("invalid","or i1 "+bothZero+", "+bothSpecial);
    const auto nan=emit("nan","or i1 "+nanInput+", "+invalid);
    const auto infinite=emit("infinite","or i1 "+a.special+", "+b.zero);
    const auto zero=emit("zero","or i1 "+a.zero+", "+b.special);
    const auto finite=emit("finite","select i1 "+zero+", "+integer+" 0, "+integer+" "+rounded.bits);
    const auto magnitude=emit("magnitude","select i1 "+infinite+", "+integer+" "+std::to_string(width==64?UINT64_C(9218868437227405312):UINT64_C(2139095040))+", "+integer+" "+finite);
    const auto bits=emit("bits","select i1 "+nan+", "+integer+" "+std::to_string(width==64?UINT64_C(9221120237041090560):UINT64_C(2143289344))+", "+integer+" "+magnitude);
    return emit("signedBits","or "+integer+" "+bits+", "+sign);
}

template<class Emit>
std::string emitDoubleRemainder(const Emit &emit,const IntegerFloatOperand &a,const IntegerFloatOperand &b)
{
    const auto leadA=leadingIntegerBit(integerEmitter(emit,"aLead."),a.significand);
    const auto leadB=leadingIntegerBit(integerEmitter(emit,"bLead."),b.significand);
    const auto shiftA=emit("shiftA","sub i64 52, "+leadA);
    const auto shiftB=emit("shiftB","sub i64 52, "+leadB);
    const auto sigA=emit("sigA","shl i64 "+a.significand+", "+shiftA);
    const auto sigB=emit("sigB","shl i64 "+b.significand+", "+shiftB);
    const auto expA=emit("expA","sub i64 "+a.effective+", "+shiftA);
    const auto expB=emit("expB","sub i64 "+b.effective+", "+shiftB);
    const auto expLess=emit("expLess","icmp slt i64 "+expA+", "+expB);
    const auto expEqual=emit("expEqual","icmp eq i64 "+expA+", "+expB);
    const auto sigLess=emit("sigLess","icmp ult i64 "+sigA+", "+sigB);
    const auto sigWins=emit("sigWins","and i1 "+expEqual+", "+sigLess);
    const auto less=emit("less","or i1 "+expLess+", "+sigWins);
    const auto rawDistance=emit("rawDistance","sub i64 "+expA+", "+expB);
    auto distance=emit("distance","select i1 "+less+", i64 0, i64 "+rawDistance);
    const auto divisor=emit("divisor","select i1 "+b.zero+", i64 1, i64 "+sigB);
    auto remainder=emit("remainder","urem i64 "+sigA+", "+divisor);
    constexpr unsigned maxExponentDifference=1023+1074;
    constexpr unsigned chunk=64-53;
    for(unsigned start=0;start<maxExponentDifference;start+=chunk){
        const auto suffix=std::to_string(start);
        const auto more=emit("more"+suffix,"icmp ugt i64 "+distance+", "+std::to_string(chunk));
        const auto shift=emit("shift"+suffix,"select i1 "+more+", i64 "+std::to_string(chunk)+", i64 "+distance);
        const auto shifted=emit("shifted"+suffix,"shl i64 "+remainder+", "+shift);
        remainder=emit("remainder"+suffix,"urem i64 "+shifted+", "+divisor);
        distance=emit("distance"+suffix,"sub i64 "+distance+", "+shift);
    }
    const auto base=emit("base","sub i64 "+expB+", 1075");
    const auto normalized=normalizeWideFloat(integerEmitter(emit,"normalize."),{remainder,"0"},base);
    const auto rounded=roundWideFloat(integerEmitter(emit,"pack."),normalized);
    const auto sign=emit("sign","and i64 "+a.bits+", 9223372036854775808");
    const auto finite=emit("finite","or i64 "+sign+", "+rounded.bits);
    const auto aUnchanged=emit("aUnchanged","or i1 "+a.zero+", "+less);
    const auto unchanged=emit("unchanged","or i1 "+aUnchanged+", "+b.special);
    const auto selected=emit("selected","select i1 "+unchanged+", i64 "+a.bits+", i64 "+finite);
    const auto invalid=emit("invalid","or i1 "+a.special+", "+b.zero);
    const auto nan=emit("nan","or i1 "+invalid+", "+b.nan);
    return emit("bits","select i1 "+nan+", i64 9221120237041090560, i64 "+selected);
}

template<class Emit>
std::string emitIntegerToDouble(const Emit &emit,const std::string &source,unsigned width,bool signedValue)
{
    const auto type="i"+std::to_string(width);
    const auto extended=width==64?source:emit("extended",std::string(signedValue?"sext ":"zext ")+type+" "+source+" to i64");
    const auto negative=signedValue?emit("negative","icmp slt i64 "+extended+", 0"):"false";
    const auto negated=emit("negated","sub i64 0, "+extended);
    const auto magnitude=emit("magnitude","select i1 "+negative+", i64 "+negated+", i64 "+extended);
    const auto value=normalizeWideFloat(integerEmitter(emit,"normalize."),{magnitude,"0"},"0");
    const auto rounded=roundWideFloat(integerEmitter(emit,"pack."),value);
    const auto sign=emit("sign","select i1 "+negative+", i64 9223372036854775808, i64 0");
    return emit("bits","or i64 "+sign+", "+rounded.bits);
}

template<class Emit>
std::string emitDoubleToInteger(const Emit &emit,const std::string &bits,unsigned width,bool signedValue)
{
    const auto a=decodeIntegerFloat(emit,"a",bits,64,52);
    const auto negative=emit("negative","icmp slt i64 "+bits+", 0");
    const auto exponent=emit("exponent","sub i64 "+a.effective+", 1023");
    const auto fractional=emit("fractional","icmp slt i64 "+exponent+", 0");
    const auto left=emit("left","icmp sge i64 "+exponent+", 52");
    const auto leftShiftRaw=emit("leftShiftRaw","sub i64 "+exponent+", 52");
    const auto leftShift=emit("leftShift","and i64 "+leftShiftRaw+", 63");
    const auto rightShiftRaw=emit("rightShiftRaw","sub i64 52, "+exponent);
    const auto rightShift=emit("rightShift","and i64 "+rightShiftRaw+", 63");
    const auto shiftedLeft=emit("shiftedLeft","shl i64 "+a.significand+", "+leftShift);
    const auto shiftedRight=emit("shiftedRight","lshr i64 "+a.significand+", "+rightShift);
    const auto shifted=emit("shifted","select i1 "+left+", i64 "+shiftedLeft+", i64 "+shiftedRight);
    const auto magnitude=emit("magnitude","select i1 "+fractional+", i64 0, i64 "+shifted);
    const auto limit=std::to_string(signedValue?width-1:width);
    const auto overflow=emit("overflow","icmp sge i64 "+exponent+", "+limit);
    const auto max=std::to_string(signedValue?(1ull<<(width-1))-1:width==64?UINT64_MAX:(1ull<<width)-1);
    const auto positive=emit("positive","select i1 "+overflow+", i64 "+max+", i64 "+magnitude);
    std::string result;
    if(signedValue){
        const auto negated=emit("negated","sub i64 0, "+magnitude);
        const auto min=std::to_string(0ull-(1ull<<(width-1)));
        const auto negativeValue=emit("negativeValue","select i1 "+overflow+", i64 "+min+", i64 "+negated);
        result=emit("signed","select i1 "+negative+", i64 "+negativeValue+", i64 "+positive);
    }else result=emit("unsigned","select i1 "+negative+", i64 0, i64 "+positive);
    return emit("result","select i1 "+a.nan+", i64 0, i64 "+result);
}

template<class Emit>
std::string emitFloatToDouble(const Emit &emit,const std::string &source,unsigned width,bool flush)
{
    const auto fraction=width==16?10u:23u;
    const auto bias=width==16?15u:127u;
    const auto exponentMask=(1ull<<(width-fraction-1))-1;
    const auto hidden=1ull<<fraction;
    const auto sourceType=std::string(width==16?"half":"float"),integerType="i"+std::to_string(width);
    const auto raw=emit("raw","bitcast "+sourceType+" "+source+" to "+integerType);
    const auto bits=emit("wide","zext "+integerType+" "+raw+" to i64");
    const auto sourceSign=emit("sourceSign","and i64 "+bits+", "+std::to_string(1ull<<(width-1)));
    const auto sign=emit("sign","shl i64 "+sourceSign+", "+std::to_string(64-width));
    const auto high=emit("high","lshr i64 "+bits+", "+std::to_string(fraction));
    const auto exponent=emit("exponent","and i64 "+high+", "+std::to_string(exponentMask));
    const auto mantissa=emit("mantissa","and i64 "+bits+", "+std::to_string(hidden-1));
    const auto subnormal=emit("subnormal","icmp eq i64 "+exponent+", 0");
    const auto significant=emit("significant","or i64 "+mantissa+", "+std::to_string(hidden));
    const auto sig=emit("sig","select i1 "+subnormal+", i64 "+mantissa+", i64 "+significant);
    const auto effective=emit("effective","select i1 "+subnormal+", i64 1, i64 "+exponent);
    const auto base=emit("base","sub i64 "+effective+", "+std::to_string(bias+fraction));
    const auto value=normalizeWideFloat(integerEmitter(emit,"normalize."),{sig,"0"},base);
    auto rounded=roundWideFloat(integerEmitter(emit,"pack."),value).bits;
    if(flush)rounded=emit("flushed","select i1 "+subnormal+", i64 0, i64 "+rounded);
    const auto special=emit("special","icmp eq i64 "+exponent+", "+std::to_string(exponentMask));
    const auto payloadSet=emit("payloadSet","icmp ne i64 "+mantissa+", 0");
    const auto payload=emit("payload","shl i64 "+mantissa+", "+std::to_string(52-fraction));
    const auto nan=emit("nan","or i64 "+payload+", 9221120237041090560");
    const auto specialBits=emit("specialBits","select i1 "+payloadSet+", i64 "+nan+", i64 9218868437227405312");
    const auto finite=emit("finite","select i1 "+special+", i64 "+specialBits+", i64 "+rounded);
    return emit("bits","or i64 "+sign+", "+finite);
}

struct DoubleComparison {std::string unordered,equal,less,keyLess,aNaN,bNaN;};
template<class Emit>
DoubleComparison emitDoubleComparison(const Emit &emit,const std::string &a,const std::string &b)
{
    DoubleComparison c{};
    const auto magA=emit("magA","and i64 "+a+", 9223372036854775807");
    const auto magB=emit("magB","and i64 "+b+", 9223372036854775807");
    c.aNaN=emit("aNaN","icmp ugt i64 "+magA+", 9218868437227405312");
    c.bNaN=emit("bNaN","icmp ugt i64 "+magB+", 9218868437227405312");
    c.unordered=emit("unordered","or i1 "+c.aNaN+", "+c.bNaN);
    const auto same=emit("same","icmp eq i64 "+a+", "+b);
    const auto combined=emit("combined","or i64 "+magA+", "+magB);
    const auto bothZero=emit("bothZero","icmp eq i64 "+combined+", 0");
    c.equal=emit("equal","or i1 "+same+", "+bothZero);
    const auto encode=[&](const std::string &name,const std::string &bits){
        const auto negative=emit(name+".negative","icmp slt i64 "+bits+", 0");
        const auto mask=emit(name+".mask","select i1 "+negative+", i64 -1, i64 9223372036854775808");
        return emit(name+".key","xor i64 "+bits+", "+mask);
    };
    const auto keyA=encode("a",a),keyB=encode("b",b);
    c.keyLess=emit("keyLess","icmp ult i64 "+keyA+", "+keyB);
    const auto distinct=emit("distinct","xor i1 "+c.equal+", true");
    c.less=emit("less","and i1 "+c.keyLess+", "+distinct);
    return c;
}

template<class Emit>
std::string emitDoubleMinMax(const Emit &emit,const std::string &a,const std::string &b,bool maximum)
{
    const auto comparison=emitDoubleComparison(emit,a,b);
    const auto ordered=emit("ordered","select i1 "+comparison.keyLess+", i64 "+(maximum?b:a)+", i64 "+(maximum?a:b));
    const auto bSelected=emit("bSelected","select i1 "+comparison.bNaN+", i64 "+a+", i64 "+ordered);
    return emit("result","select i1 "+comparison.aNaN+", i64 "+b+", i64 "+bSelected);
}

template<class Emit>
std::pair<std::string,std::string> splitDoubleBits(const Emit &emit,const std::string &bits)
{
    const auto lo=emit("lo","trunc i64 "+bits+" to i32");
    const auto shifted=emit("shifted","lshr i64 "+bits+", 32");
    const auto hi=emit("hi","trunc i64 "+shifted+" to i32");
    return {lo,hi};
}

template<class Emit>
std::string emitDoubleWaveMove(const Emit &emit,const std::string &value,const std::string &operation,
    std::uint32_t opcode,const std::string &arguments)
{
    const auto [lo,hi]=splitDoubleBits(integerEmitter(emit,"split."),value);
    const auto prefix="call i32 "+operation+"(i32 "+std::to_string(opcode)+", i32 ";
    const auto low=emit("low",prefix+lo+arguments+")");
    const auto high=emit("high",prefix+hi+arguments+")");
    const auto lowWide=emit("lowWide","zext i32 "+low+" to i64");
    const auto highWide=emit("highWide","zext i32 "+high+" to i64");
    const auto shifted=emit("shifted","shl i64 "+highWide+", 32");
    return emit("bits","or i64 "+lowWide+", "+shifted);
}

template<class Emit>
std::string waveLaneForRank(const Emit &emit,const std::string &active,const std::string &rank)
{
    auto mask=active,index=rank;
    std::string lane="0";
    for(unsigned step:{16u,8u,4u,2u,1u}){
        const auto suffix=std::to_string(step);
        const auto low=emit("low"+suffix,"and i32 "+mask+", "+std::to_string((1u<<step)-1));
        const auto count=emit("count"+suffix,"call i32 @dx.op.unaryBits.i32(i32 31, i32 "+low+")");
        const auto upper=emit("upper"+suffix,"icmp uge i32 "+index+", "+count);
        const auto high=emit("high"+suffix,"lshr i32 "+mask+", "+suffix);
        const auto remaining=emit("remaining"+suffix,"sub i32 "+index+", "+count);
        mask=emit("mask"+suffix,"select i1 "+upper+", i32 "+high+", i32 "+low);
        index=emit("index"+suffix,"select i1 "+upper+", i32 "+remaining+", i32 "+index);
        const auto offset=emit("offset"+suffix,"select i1 "+upper+", i32 "+suffix+", i32 0");
        lane=emit("lane"+suffix,"add i32 "+lane+", "+offset);
    }
    return lane;
}

template<class Emit>
std::string emitDoubleWaveScan(const Emit &emit,const std::string &value,unsigned operation,
    bool prefix,const std::string &groupMask)
{
    const auto ballot=emit("ballot","call %dx.types.fouri32 @dx.op.waveActiveBallot(i32 116, i1 true)");
    const auto active=emit("active","extractvalue %dx.types.fouri32 "+ballot+", 0");
    const auto mask=groupMask.empty()?active:emit("group","and i32 "+active+", "+groupMask);
    const auto lane=emit("lane","call i32 @dx.op.waveGetLaneIndex(i32 111)");
    const auto laneBit=emit("laneBit","shl i32 1, "+lane);
    const auto before=emit("before","sub i32 "+laneBit+", 1");
    const auto preceding=emit("preceding","and i32 "+mask+", "+before);
    const auto rank=emit("rank","call i32 @dx.op.unaryBits.i32(i32 31, i32 "+preceding+")");
    const auto count=emit("count","call i32 @dx.op.unaryBits.i32(i32 31, i32 "+mask+")");
    auto accumulated=value;
    for(unsigned stride:{1u,2u,4u,8u,16u}){
        const auto step=integerEmitter(emit,"scan"+std::to_string(stride)+".");
        const auto canRead=step("canRead","icmp uge i32 "+rank+", "+std::to_string(stride));
        const auto predecessor=step("predecessor","sub i32 "+rank+", "+std::to_string(stride));
        const auto safeRank=step("safeRank","select i1 "+canRead+", i32 "+predecessor+", i32 "+rank);
        const auto candidate=waveLaneForRank(integerEmitter(step,"rank."),mask,safeRank);
        const auto target=step("target","select i1 "+canRead+", i32 "+candidate+", i32 "+lane);
        const auto previous=emitDoubleWaveMove(integerEmitter(step,"move."),accumulated,"@dx.op.waveReadLaneAt.i32",117,", i32 "+target);
        const auto math=integerEmitter(step,"math.");
        std::string combined;
        if(operation<2){
            const auto a=decodeIntegerFloat(math,"a",previous,64,52);
            const auto b=decodeIntegerFloat(math,"b",accumulated,64,52);
            combined=operation==0?emitIntegerFloatAdd(math,a,b,64,52,false):emitWideFloatProduct(math,a,b,nullptr);
        }else combined=emitDoubleMinMax(math,previous,accumulated,operation==3);
        accumulated=step("accumulated","select i1 "+canRead+", i64 "+combined+", i64 "+accumulated);
    }
    const auto available=emit("available","icmp ne i32 "+(prefix?rank:count)+", 0");
    const auto targetRank=emit("targetRank","sub i32 "+(prefix?rank:count)+", 1");
    const auto safeRank=emit("safeRank","select i1 "+available+", i32 "+targetRank+", i32 0");
    const auto candidate=waveLaneForRank(integerEmitter(emit,"finalRank."),mask,safeRank);
    const auto target=emit("target","select i1 "+available+", i32 "+candidate+", i32 "+lane);
    const auto result=emitDoubleWaveMove(integerEmitter(emit,"result."),accumulated,"@dx.op.waveReadLaneAt.i32",117,", i32 "+target);
    if(!prefix)return result;
    return emit("prefix","select i1 "+available+", i64 "+result+", i64 "+(operation==1?"4607182418800017408":"0"));
}

template<class Emit>
std::string emitDoubleWaveKey(const Emit &emit,const std::string &value)
{
    const auto magnitude=emit("magnitude","and i64 "+value+", 9223372036854775807");
    const auto zero=emit("zero","icmp eq i64 "+magnitude+", 0");
    const auto nan=emit("nan","icmp ugt i64 "+magnitude+", 9218868437227405312");
    const auto canonical=emit("canonical","select i1 "+zero+", i64 0, i64 "+value);
    const auto lane=emit("lane","call i32 @dx.op.waveGetLaneIndex(i32 111)");
    const auto wide=emit("wide","zext i32 "+lane+" to i64");
    const auto unique=emit("unique","or i64 "+wide+", 9221120237041090560");
    return emit("key","select i1 "+nan+", i64 "+unique+", i64 "+canonical);
}

template<class Emit>
std::string emitDoubleToFloat(const Emit &emit,const std::string &bits,unsigned width,bool flush)
{
    const auto fraction=width==16?10u:23u;
    const auto bias=width==16?15u:127u;
    const auto hidden=1ull<<fraction;
    const auto exponentMask=(1ull<<(width-fraction-1))-1;
    const auto infinityBits=exponentMask<<fraction;
    const auto a=decodeIntegerFloat(emit,"a",bits,64,52);
    const auto sourceSign=emit("sourceSign","lshr i64 "+bits+", "+std::to_string(64-width));
    const auto sign=emit("sign","and i64 "+sourceSign+", "+std::to_string(1ull<<(width-1)));
    const auto targetExp=emit("targetExp","sub i64 "+a.effective+", "+std::to_string(1023-bias));
    const auto normal=emit("normal","icmp sgt i64 "+targetExp+", 0");
    const auto normalShift=std::to_string(52-fraction);
    const auto subShift=emit("subShift","sub i64 "+std::to_string(53-fraction)+", "+targetExp);
    const auto shift=emit("shift","select i1 "+normal+", i64 "+normalShift+", i64 "+subShift);
    const auto tooSmall=emit("tooSmall","icmp ugt i64 "+shift+", 53");
    const auto boundedShift=emit("boundedShift","select i1 "+tooSmall+", i64 53, i64 "+shift);
    const auto quotient=emit("quotient","lshr i64 "+a.significand+", "+boundedShift);
    const auto maskTop=emit("maskTop","shl i64 1, "+boundedShift);
    const auto mask=emit("mask","sub i64 "+maskTop+", 1");
    const auto lost=emit("lost","and i64 "+a.significand+", "+mask);
    const auto halfway=emit("halfway","lshr i64 "+maskTop+", 1");
    const auto above=emit("above","icmp ugt i64 "+lost+", "+halfway);
    const auto tied=emit("tied","icmp eq i64 "+lost+", "+halfway);
    const auto parity=emit("parity","and i64 "+quotient+", 1");
    const auto odd=emit("odd","icmp ne i64 "+parity+", 0");
    const auto tiedOdd=emit("tiedOdd","and i1 "+tied+", "+odd);
    const auto roundUp=emit("roundUp","or i1 "+above+", "+tiedOdd);
    const auto increment=emit("increment","zext i1 "+roundUp+" to i64");
    const auto rounded=emit("rounded","add i64 "+quotient+", "+increment);
    const auto significand=emit("significand","select i1 "+tooSmall+", i64 0, i64 "+rounded);
    const auto carry=emit("carry","icmp uge i64 "+significand+", "+std::to_string(hidden<<1));
    const auto carryBit=emit("carryBit","zext i1 "+carry+" to i64");
    const auto finalExp=emit("finalExp","add i64 "+targetExp+", "+carryBit);
    const auto carried=emit("carried","lshr i64 "+significand+", 1");
    const auto normalSig=emit("normalSig","select i1 "+carry+", i64 "+carried+", i64 "+significand);
    const auto expBits=emit("expBits","shl i64 "+finalExp+", "+std::to_string(fraction));
    const auto mantissa=emit("mantissa","and i64 "+normalSig+", "+std::to_string(hidden-1));
    const auto packed=emit("packed","or i64 "+expBits+", "+mantissa);
    const auto overflow=emit("overflow","icmp sge i64 "+finalExp+", "+std::to_string(exponentMask));
    const auto normalBits=emit("normalBits","select i1 "+overflow+", i64 "+std::to_string(infinityBits)+", i64 "+packed);
    auto finite=emit("finite","select i1 "+normal+", i64 "+normalBits+", i64 "+significand);
    if(flush){
        const auto denormal=emit("denormal","icmp ult i64 "+finite+", "+std::to_string(hidden));
        finite=emit("flushed","select i1 "+denormal+", i64 0, i64 "+finite);
    }
    const auto payload=emit("payload","lshr i64 "+a.mantissa+", "+normalShift);
    const auto nanBits=emit("nanBits","or i64 "+payload+", "+std::to_string(infinityBits|(hidden>>1)));
    const auto specialBits=emit("specialBits","select i1 "+a.nan+", i64 "+nanBits+", i64 "+std::to_string(infinityBits));
    const auto result=emit("result","select i1 "+a.special+", i64 "+specialBits+", i64 "+finite);
    const auto signedBits=emit("signedBits","or i64 "+sign+", "+result);
    return emit("bits","trunc i64 "+signedBits+" to i"+std::to_string(width));
}
}

namespace {
bool projectDoubleTypeAnnotations(ModuleText &doc)
{
    Fields groups;
    if(!doc.has("!dx.typeAnnotations"))return true;
    if(!doc.get("!dx.typeAnnotations",groups))return false;
    std::set<std::string> visited;
    const auto field=[&](const std::string &reference){
        if(reference=="null"||!visited.insert(reference).second)return true;
        Fields values;
        if(!doc.get(reference,values)||values.size()%2)return false;
        bool changed=false;
        for(std::size_t n=0;n<values.size();n+=2){
            std::uint32_t tag=0,component=0;
            if(!value32(values[n],tag))return false;
            if(tag==7&&value32(values[n+1],component)&&component==10){
                values[n+1]="i32 7";changed=true;
            }
        }
        if(changed)doc.set(reference,values);
        return true;
    };
    for(const auto &group:groups){
        Fields table;std::uint32_t tag=0;
        if(!doc.get(group,table)||table.empty()||table.size()%2!=1||!value32(table[0],tag)||tag>1)return false;
        for(std::size_t n=1;n<table.size();n+=2){
            Fields annotations;
            if(!doc.get(table[n+1],annotations))return false;
            if(tag==0){
                for(std::size_t f=1;f<annotations.size();++f)if(!field(annotations[f]))return false;
            }else{
                for(const auto &parameter:annotations){
                    Fields values;
                    if(!doc.get(parameter,values)||values.size()!=3||!field(values[1]))return false;
                }
            }
        }
    }
    return true;
}
}

static void emitAtomic64Value(std::string &definitions,unsigned op,const std::string &old,const std::string &input,const std::string &compare)
{
    if(op<4){constexpr const char *ops[]={"add","and","or","xor"};definitions+="  %new = "+std::string(ops[op])+" i64 "+old+", "+input+"\n";}
    else if(op==8)definitions+="  %new = add i64 "+input+", 0\n";
    else if(op==9)definitions+="  %match = icmp eq i64 "+old+", "+compare+"\n  %new = select i1 %match, i64 "+input+", i64 "+old+"\n";
    else {constexpr const char *ops[]={"slt","sgt","ult","ugt"};definitions+="  %match = icmp "+std::string(ops[op-4])+" i64 "+input+", "+old+"\n  %new = select i1 %match, i64 "+input+", i64 "+old+"\n";}
}

static void emitAtomic64Loop(std::string &definitions,unsigned op,bool fragment,std::string_view groupLock,
    std::string_view load,std::string_view store,bool uniformTarget=false,bool raytracingLibrary=false)
{
    const bool shared=!groupLock.empty();
    const std::string initialDone=fragment?"%helper":"false";
    const auto fence="  call void @dx.op.barrier(i32 80, i32 "+std::to_string(shared?8:2)+")\n";
    if(raytracingLibrary){
        definitions+="  br label %loop\nloop:\n"
            "  %done = phi i1 [ false, %entry ], [ %nextDone, %join ]\n"
            "  %result = phi i64 [ 0, %entry ], [ %nextResult, %join ]\n"
            "  br i1 %done, label %join, label %attempt\nattempt:\n"
            "  %cas = call i32 @dx.op.atomicCompareExchange.i32(i32 79, %dx.types.Handle %lock, i32 0, i32 undef, i32 undef, i32 0, i32 1)\n"
            "  %owned = icmp eq i32 %cas, 0\n"
            "  br i1 %owned, label %critical, label %join\ncritical:\n"+fence;
        definitions+=load;
        emitAtomic64Value(definitions,op,"%old","%input","%compare");
        definitions+=store;
        definitions+=fence+"  %released = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle %lock, i32 8, i32 0, i32 undef, i32 undef, i32 0)\n"
            "  br label %join\njoin:\n"
            "  %nextDone = phi i1 [ true, %loop ], [ false, %attempt ], [ true, %critical ]\n"
            "  %nextResult = phi i64 [ %result, %loop ], [ 0, %attempt ], [ %old, %critical ]\n"
            "  %pending = xor i1 %nextDone, true\n"
            "  %any = call i1 @dx.op.waveAnyTrue(i32 113, i1 %pending)\n"
            "  br i1 %any, label %loop, label %exit\nexit:\n"
            "  ret i64 %nextResult\n}\n";
        return;
    }
    if(fragment)definitions+="  %helper = call i1 @dx.op.isHelperLane.i1(i32 221)\n";
    definitions+="  %lane = call i32 @dx.op.waveGetLaneIndex(i32 111)\n"
        "  %initialCandidate = select i1 "+initialDone+", i32 -1, i32 %lane\n"
        "  %ownerLane = call i32 @dx.op.waveActiveOp.i32(i32 119, i32 %initialCandidate, i8 2, i8 1)\n"
        "  %initialPending = xor i1 "+initialDone+", true\n"
        "  %ownerMatch = icmp eq i32 %lane, %ownerLane\n  %owner = and i1 %ownerMatch, %initialPending\n"
        "  %hasPending = call i1 @dx.op.waveAnyTrue(i32 113, i1 %initialPending)\n"
        "  br i1 %hasPending, label %acquire, label %empty\nacquire:\n"
        "  br i1 %owner, label %"+std::string(shared?"claim":"poll")+", label %acquired\n";
    if(!shared)definitions+="poll:\n  %lockValue = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle %lock, i32 2, i32 0, i32 undef, i32 undef, i32 0)\n"
        "  %available = icmp eq i32 %lockValue, 0\n  br i1 %available, label %claim, label %acquired\n";
    definitions+="claim:\n";
    if(shared)definitions+="  %cas = cmpxchg i32 addrspace(3)* "+std::string(groupLock)+", i32 0, i32 1 seq_cst seq_cst\n"
        "  %owned = extractvalue { i32, i1 } %cas, 1\n";
    else definitions+="  %previous = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle %lock, i32 8, i32 0, i32 undef, i32 undef, i32 1)\n"
        "  %owned = icmp eq i32 %previous, 0\n";
    definitions+="  br label %acquired\nacquired:\n  %owns = phi i1 [ false, %acquire ], [ %owned, %claim ]"+
        std::string(shared?"":", [ false, %poll ]")+"\n"
        "  %anyOwner = call i1 @dx.op.waveAnyTrue(i32 113, i1 %owns)\n  br i1 %anyOwner, label %ready, label %acquire\nready:\n"+fence;
    const auto emit=[&](const std::string &name,const std::string &expression){
        const auto id="%"+name;definitions+="  "+id+" = "+expression+"\n";return id;
    };
    std::string initialValue;
    if(uniformTarget){
        definitions+="  br i1 %owner, label %loadUniform, label %loadedUniform\nloadUniform:\n";
        definitions+=load;
        definitions+="  br label %loadedUniform\nloadedUniform:\n  %initialValue = phi i64 [ 0, %ready ], [ %old, %loadUniform ]\n";
        initialValue=emitDoubleWaveMove(integerEmitter(emit,"initial."),"%initialValue","@dx.op.waveReadLaneAt.i32",117,", i32 %ownerLane");
    }
    const std::string begin=uniformTarget?"%loadedUniform":"%ready",end=uniformTarget?"%loop":"%after";
    definitions+="  br label %loop\nloop:\n"
        "  %done = phi i1 [ "+initialDone+", "+begin+" ], [ %nextDone, "+end+" ]\n"
        "  %result = phi i64 [ 0, "+begin+" ], [ %observed, "+end+" ]\n";
    if(uniformTarget)definitions+="  %current = phi i64 [ "+initialValue+", "+begin+" ], [ %new, %loop ]\n";
    definitions+="  %candidate = select i1 %done, i32 -1, i32 %lane\n"
        "  %leader = call i32 @dx.op.waveActiveOp.i32(i32 119, i32 %candidate, i8 2, i8 1)\n"
        "  %selected = icmp eq i32 %lane, %leader\n  %waiting = xor i1 %done, true\n"
        "  %first = and i1 %selected, %waiting\n";
    if(uniformTarget){
        const auto input=emitDoubleWaveMove(integerEmitter(emit,"operand."),"%input","@dx.op.waveReadLaneAt.i32",117,", i32 %leader");
        const auto compare=op==9?emitDoubleWaveMove(integerEmitter(emit,"compare."),"%compare","@dx.op.waveReadLaneAt.i32",117,", i32 %leader"):std::string{};
        emitAtomic64Value(definitions,op,"%current",input,compare);
        definitions+="  %observed = select i1 %first, i64 %current, i64 %result\n";
    }else{
        definitions+="  br i1 %first, label %critical, label %after\ncritical:\n";
        definitions+=load;
        emitAtomic64Value(definitions,op,"%old","%input","%compare");
        definitions+=store;
        definitions+="  br label %after\nafter:\n  %observed = phi i64 [ %result, %loop ], [ %old, %critical ]\n"+fence;
    }
    definitions+="  %nextDone = or i1 %done, %first\n"
        "  %pending = xor i1 %nextDone, true\n  %any = call i1 @dx.op.waveAnyTrue(i32 113, i1 %pending)\n"
        "  br i1 %any, label %loop, label %"+std::string(uniformTarget?"storeCheck":"releaseCheck")+"\n";
    if(uniformTarget){
        definitions+="storeCheck:\n  br i1 %owner, label %storeUniform, label %storedUniform\nstoreUniform:\n";
        definitions+=store;
        definitions+="  br label %storedUniform\nstoredUniform:\n"+fence+"  br label %releaseCheck\n";
    }
    definitions+="releaseCheck:\n  br i1 %owner, label %release, label %join\nrelease:\n";
    if(shared)definitions+="  %released = atomicrmw xchg i32 addrspace(3)* "+std::string(groupLock)+", i32 0 seq_cst\n";
    else definitions+="  %released = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle %lock, i32 8, i32 0, i32 undef, i32 undef, i32 0)\n";
    definitions+="  br label %join\njoin:\n  ret i64 %observed\nempty:\n  ret i64 0\n}\n";
}

static void atomic64Access(unsigned kind,std::string &load,std::string &store)
{
    constexpr unsigned Raw=11,Structured=12,TypedBuffer=10,Group=32,Record=33;
    const bool typed=kind!=Raw&&kind!=Structured&&kind!=Group&&kind!=Record;
    if(kind==Group||kind==Record)load+="  %old = load i64, i64 addrspace("+std::to_string(kind==Group?3:6)+")* %ptr, align 8\n";
    else if(!typed)load+="  %loaded = call %dx.types.ResRet.i64 @dx.op.rawBufferLoad.i64(i32 139, %dx.types.Handle %resource, i32 %x, i32 %y, i8 1, i32 8)\n"
        "  %old = extractvalue %dx.types.ResRet.i64 %loaded, 0\n";
    else{
        if(kind==TypedBuffer)load+="  %loaded = call %dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32 68, %dx.types.Handle %resource, i32 %x, i32 undef)\n";
        else load+="  %loaded = call %dx.types.ResRet.i32 @dx.op.textureLoad.i32(i32 66, %dx.types.Handle %resource, i32 undef, i32 %x, i32 %y, i32 %z, i32 undef, i32 undef, i32 undef)\n";
        load+="  %lo = extractvalue %dx.types.ResRet.i32 %loaded, 0\n  %hi = extractvalue %dx.types.ResRet.i32 %loaded, 1\n"
            "  %low = zext i32 %lo to i64\n  %high = zext i32 %hi to i64\n  %upper = shl i64 %high, 32\n  %old = or i64 %low, %upper\n";
    }
    if(kind==Group||kind==Record)store+="  store i64 %new, i64 addrspace("+std::to_string(kind==Group?3:6)+")* %ptr, align 8\n";
    else if(!typed)store+="  call void @dx.op.rawBufferStore.i64(i32 140, %dx.types.Handle %resource, i32 %x, i32 %y, i64 %new, i64 undef, i64 undef, i64 undef, i8 1, i32 8)\n";
    else{
        store+="  %outlow = trunc i64 %new to i32\n  %shift = lshr i64 %new, 32\n  %outhigh = trunc i64 %shift to i32\n";
        if(kind==TypedBuffer)store+="  call void @dx.op.bufferStore.i32(i32 69, %dx.types.Handle %resource, i32 %x, i32 undef, i32 %outlow, i32 %outhigh, i32 0, i32 0, i8 15)\n";
        else store+="  call void @dx.op.textureStore.i32(i32 67, %dx.types.Handle %resource, i32 %x, i32 %y, i32 %z, i32 %outlow, i32 %outhigh, i32 0, i32 0, i8 15)\n";
    }
}

bool inspectWorkGraphLibraryModule(std::string_view original,bool &nodes,bool &projection)
{
    nodes=projection=false;
    ModuleText doc(original);
    Fields entries;
    if(!doc.get("!dx.entryPoints",entries))return false;
    for(const auto &key:entries){
        Fields entry,properties;
        if(!doc.get(key,entry)||entry.size()!=5)return false;
        if(entry[0]=="null"||entry[4]=="null")continue;
        if(!doc.get(entry[4],properties)||properties.size()%2)return false;
        for(std::size_t i=0;i<properties.size();i+=2){
            std::uint32_t tag=0,kind=0;
            if(value32(properties[i],tag)&&tag==8&&value32(properties[i+1],kind)&&kind==15)nodes=true;
        }
    }
    if(!nodes)return true;
    projection=original.find("@dx.op.finishedCrossGroupSharing")!=std::string_view::npos||
        original.find("@dx.op.barrierByNodeRecordHandle")!=std::string_view::npos||
        original.find("@dx.op.atomicBinOp.i64")!=std::string_view::npos||
        original.find("@dx.op.atomicCompareExchange.i64")!=std::string_view::npos;
    for(const auto &line:doc.lines){
        const auto code=rawCode(line);
        if((code.find(" = atomicrmw ")!=std::string_view::npos||code.find(" = cmpxchg ")!=std::string_view::npos)&&
            (code.find("addrspace(6)*")!=std::string_view::npos||
             code.find("i64 addrspace(3)*")!=std::string_view::npos))projection=true;
    }
    return true;
}

bool legalizeWorkGraphSharingModule(std::string_view original,std::string &variant,bool &requiresInline)
{
    variant.clear();requiresInline=false;
    ModuleText doc(original);
    struct Record {std::uint32_t size=0,alignment=0,counter=UINT32_MAX,index=0,expanded=0;};
    struct Entry {std::vector<Record> inputs,outputs;};
    std::map<std::string,Record,std::less<>> records;
    std::map<std::string,Entry,std::less<>> entries;
    const auto findTag=[](const Fields &fields,std::uint32_t tag)->std::size_t{
        for(std::size_t i=0;i+1<fields.size();i+=2){
            std::uint32_t value=0;
            if(value32(fields[i],value)&&value==tag)return i+1;
        }
        return SIZE_MAX;
    };
    bool changed=false;
    const auto recordLayout=[&](const std::string &key,Record &record){
        const auto prior=records.find(key);
        if(prior!=records.end()){record=prior->second;return true;}
        Fields io;
        if(!doc.get(key,io)||io.size()%2)return false;
        const auto flagIndex=findTag(io,1);
        std::uint32_t flags=0;
        if(flagIndex==SIZE_MAX||!value32(io[flagIndex],flags))return false;
        if(!(flags&8u)){
            const auto typeIndex=findTag(io,2);
            Fields type;
            if(typeIndex==SIZE_MAX||!doc.get(io[typeIndex],type)||type.size()%2)return false;
            const auto sizeIndex=findTag(type,0),alignmentIndex=findTag(type,2);
            if(sizeIndex==SIZE_MAX||!value32(type[sizeIndex],record.size)||!record.size)return false;
            record.alignment=4;
            if(alignmentIndex!=SIZE_MAX&&!value32(type[alignmentIndex],record.alignment))return false;
            if(!record.alignment||(record.alignment&(record.alignment-1)))return false;
            record.alignment=std::max(record.alignment,4u);
            const auto offset=(std::uint64_t(record.size)+3)&~UINT64_C(3);
            const auto index=offset+((flags&0x100u)?4:0);
            const auto expanded=(index+4+record.alignment-1)&~std::uint64_t(record.alignment-1);
            if(expanded>UINT32_MAX||doc.next==UINT32_MAX)return false;
            if(flags&0x100u)record.counter=static_cast<std::uint32_t>(offset);
            record.index=static_cast<std::uint32_t>(index);
            record.expanded=static_cast<std::uint32_t>(expanded);
            type[sizeIndex]="i32 "+std::to_string(record.expanded);
            if(alignmentIndex!=SIZE_MAX)type[alignmentIndex]="i32 "+std::to_string(record.alignment);
            else{type.push_back("i32 2");type.push_back("i32 "+std::to_string(record.alignment));}
            io[typeIndex]=doc.add(type);doc.set(key,io);changed=true;
        }
        records.emplace(key,record);
        return true;
    };
    Fields entryNames;
    if(!doc.get("!dx.entryPoints",entryNames))return false;
    for(const auto &key:entryNames){
        Fields entry,properties;
        if(!doc.get(key,entry)||entry.size()!=5||entry[0]=="null")continue;
        const auto at=entry[0].find('@');
        if(at==std::string::npos||!doc.get(entry[4],properties)||properties.size()%2)continue;
        const auto kindIndex=findTag(properties,8);
        std::uint32_t kind=0;
        if(kindIndex==SIZE_MAX||!value32(properties[kindIndex],kind)||kind!=15)continue;
        Entry layout;
        const auto gather=[&](std::uint32_t tag,std::vector<Record> &list){
            const auto index=findTag(properties,tag);
            if(index==SIZE_MAX)return true;
            Fields nodes;if(!doc.get(properties[index],nodes))return false;
            list.resize(nodes.size());
            for(std::size_t i=0;i<nodes.size();++i)if(!recordLayout(nodes[i],list[i]))return false;
            return true;
        };
        if(!gather(20,layout.inputs)||!gather(21,layout.outputs))return false;
        if(!entries.emplace(entry[0].substr(at),std::move(layout)).second)return false;
    }
    const bool wideRequested=original.find("@dx.op.atomicBinOp.i64")!=std::string_view::npos||
        original.find("@dx.op.atomicCompareExchange.i64")!=std::string_view::npos||
        std::any_of(doc.lines.begin(),doc.lines.end(),[](const auto &line){
            const auto code=rawCode(line);
            return (code.find(" = atomicrmw ")!=std::string_view::npos||code.find(" = cmpxchg ")!=std::string_view::npos)&&
                code.find("i64 addrspace(3)*")!=std::string_view::npos;
        });
    if(!changed&&!wideRequested)return true;
    std::string prefix="asb.wg.share.";
    while(original.find(prefix)!=std::string_view::npos)prefix+="x";
    const std::string flag="@"+prefix+"flag";
    const std::string atomicResource="@"+prefix+"resource",atomicType="%struct."+prefix+"resource";
    const std::string wideLock="@"+prefix+"lock",wideLockType="%struct."+prefix+"lock";
    const std::string groupLock="@"+prefix+"groupLock";
    constexpr unsigned groupKind=32,recordKind=33;
    std::map<std::pair<unsigned,unsigned>,std::string> wideOperations;
    const auto wideHelper=[&](unsigned kind,unsigned operation){
        const auto key=std::make_pair(kind,operation);
        const auto found=wideOperations.find(key);
        if(found!=wideOperations.end())return found->second;
        return wideOperations.emplace(key,"@"+prefix+"atomic64."+std::to_string(kind)+"."+std::to_string(operation)).first->second;
    };
    struct Wrapper {std::string type,function;};
    std::map<std::tuple<std::string,std::uint32_t,std::uint32_t,std::uint32_t>,Wrapper> wrappers;
    std::vector<std::string> declarations;
    std::set<std::string> projectedFunctions;
    const auto operand=[](std::string_view typed){
        const auto separator=typed.rfind(' ');
        return separator==std::string_view::npos?std::string{}:std::string(trim(typed.substr(separator+1)));
    };
    struct RecordTypeLayout {
        std::uint64_t size=0,alignment=1,bits=0;
        std::vector<std::pair<std::string,std::uint64_t>> members;
        std::string element;
    };
    std::map<std::string,std::string,std::less<>> typeDefinitions;
    std::map<std::string,RecordTypeLayout,std::less<>> typeLayouts;
    std::set<std::string> resolving;
    std::map<std::uint32_t,std::uint32_t> integerAlign{{1,1},{8,1},{16,2},{32,4},{64,4}},
        floatAlign{{16,2},{32,4},{64,8},{128,16}},vectorAlign{{64,8},{128,16}};
    std::uint32_t aggregateAlign=1;
    for(const auto &line:doc.lines){
        const auto code=rawCode(line);
        const auto type=code.find(" = type ");
        if(begins(code,"%")&&type!=std::string_view::npos)
            typeDefinitions.emplace(std::string(code.substr(0,type)),std::string(trim(code.substr(type+8))));
        if(!begins(code,"target datalayout = \"")||code.back()!='"')continue;
        auto spec=code.substr(21,code.size()-22);
        while(!spec.empty()){
            const auto end=spec.find('-');const auto field=spec.substr(0,end);
            const auto colon=field.find(':');
            if(colon!=std::string_view::npos&&!field.empty()){
                const auto next=field.find(':',colon+1);
                std::uint32_t bits=0,alignment=0;
                if((field[0]=='i'||field[0]=='f'||field[0]=='v'||field[0]=='a')&&
                    (field[0]=='a'||number(field.substr(1,colon-1),bits))&&
                    number(field.substr(colon+1,next==std::string_view::npos?next:next-colon-1),alignment)&&
                    alignment%8==0){
                    const auto bytes=std::max(1u,alignment/8);
                    if(bytes&(bytes-1))return false;
                    if(field[0]=='a')aggregateAlign=bytes;
                    else (field[0]=='i'?integerAlign:field[0]=='f'?floatAlign:vectorAlign)[bits]=bytes;
                }
            }
            if(end==std::string_view::npos)break;spec.remove_prefix(end+1);
        }
    }
    const auto alignUp=[](std::uint64_t size,std::uint64_t alignment){return (size+alignment-1)&~(alignment-1);};
    const auto layoutFor=[&](auto &&self,std::string type)->const RecordTypeLayout *{
        if(const auto found=typeLayouts.find(type);found!=typeLayouts.end())return &found->second;
        if(!resolving.insert(type).second)return nullptr;
        RecordTypeLayout layout;
        const auto body=typeDefinitions.find(type);
        const auto source=body==typeDefinitions.end()?std::string_view(type):std::string_view(body->second);
        const bool packed=begins(source,"<{")&&source.size()>=4&&source.substr(source.size()-2)=="}>";
        if(packed||(begins(source,"{")&&source.back()=='}')){
            Fields members;
            const auto contents=packed?source.substr(1,source.size()-2):source;
            if(!tuple("!"+std::string(contents),members))return nullptr;
            layout.alignment=packed?1:aggregateAlign;
            for(const auto &member:members){
                const auto *part=self(self,member);if(!part)return nullptr;
                const auto alignment=packed?1:part->alignment;
                layout.size=alignUp(layout.size,alignment);
                layout.members.emplace_back(member,layout.size);
                layout.size+=part->size;layout.alignment=std::max(layout.alignment,alignment);
                if(layout.size>UINT32_MAX)return nullptr;
            }
            layout.size=alignUp(layout.size,layout.alignment);
        }else if((begins(source,"[")&&source.back()==']')||(begins(source,"<")&&source.back()=='>')){
            const auto elements=trim(source.substr(1,source.size()-2));
            const auto separator=elements.find(" x ");
            std::uint32_t count=0;
            if(separator==std::string_view::npos||!number(elements.substr(0,separator),count))return nullptr;
            layout.element=std::string(trim(elements.substr(separator+3)));
            const auto *part=self(self,layout.element);if(!part)return nullptr;
            if(source.front()=='['){
                layout.alignment=part->alignment;layout.size=part->size*count;
            }else{
                if(!count||!part->bits||part->bits>UINT32_MAX/count)return nullptr;
                layout.bits=part->bits*count;const auto bytes=(layout.bits+7)/8;
                const auto found=vectorAlign.find(static_cast<std::uint32_t>(layout.bits));
                if(found!=vectorAlign.end())layout.alignment=found->second;
                else while(layout.alignment<bytes)layout.alignment*=2;
                layout.size=alignUp(bytes,layout.alignment);
            }
        }else{
            std::uint32_t bits=0;
            const bool integer=begins(source,"i")&&number(source.substr(1),bits);
            if(!integer){
                if(source=="half")bits=16;else if(source=="float")bits=32;
                else if(source=="double")bits=64;else return nullptr;
            }
            if(!bits)return nullptr;
            const auto &alignments=integer?integerAlign:floatAlign;
            auto found=alignments.lower_bound(bits);if(found==alignments.end())--found;
            layout.bits=bits;layout.alignment=found->second;
            layout.size=alignUp((std::uint64_t(bits)+7)/8,layout.alignment);
        }
        if(layout.size>UINT32_MAX)return nullptr;
        resolving.erase(type);
        return &typeLayouts.emplace(std::move(type),std::move(layout)).first->second;
    };
    const auto wrapperFor=[&](const Record &record,std::string type)->Wrapper{
        const auto key=std::make_tuple(type,record.counter,record.index,record.expanded);
        const auto found=wrappers.find(key);
        if(found!=wrappers.end())return found->second;
        const auto *layout=layoutFor(layoutFor,type);
        if(!layout)return {};
        const auto first=alignUp(layout->size,4),index=first+(record.counter!=UINT32_MAX?4:0);
        const auto natural=std::max<std::uint64_t>(layout->alignment,4);
        const auto total=alignUp(index+4,natural);
        if(index!=record.index||total>record.expanded||record.expanded%natural)return {};
        const auto tail=record.expanded-(index+4);
        const auto id=std::to_string(wrappers.size());
        Wrapper wrapper{"%struct."+prefix+"record."+id,"@dx.op.getNodeRecordPtr.struct."+prefix+"record."+id};
        declarations.push_back(wrapper.type+" = type { "+type+
            (record.counter!=UINT32_MAX?", i32":"")+", i32"+
            (tail?", ["+std::to_string(tail/4)+" x i32]":"")+" }");
        declarations.push_back("declare "+wrapper.type+" addrspace(6)* "+wrapper.function+
            "(i32, %dx.types.NodeRecordHandle, i32) nounwind readnone");
        wrappers.emplace(key,wrapper);return wrapper;
    };
    struct RecordPointer {
        std::string record;
        Wrapper wrapper;
        Record layout;
        std::int64_t offset=0;
        std::vector<std::pair<std::string,std::uint64_t>> terms;
    };
    std::map<std::string,RecordPointer,std::less<>> pointers;
    const auto indexOffset=[&](RecordPointer &pointer,std::string_view argument,std::uint64_t stride){
        const auto split=argument.find(' ');
        if(split==std::string_view::npos||argument.front()!='i')return false;
        std::uint32_t bits=0;
        if(!number(argument.substr(1,split-1),bits)||!bits||bits>64)return false;
        const auto value=trim(argument.substr(split+1));
        if(!value.empty()&&value.front()=='%'){
            pointer.terms.emplace_back(std::string(argument),stride);return true;
        }
        std::int64_t index=0;
        const auto parsed=std::from_chars(value.data(),value.data()+value.size(),index);
        if(parsed.ec!=std::errc()||parsed.ptr!=value.data()+value.size()||index<INT32_MIN||index>INT32_MAX)return false;
        const auto delta=index*static_cast<std::int64_t>(stride);
        if((delta>0&&pointer.offset>INT64_MAX-delta)||(delta<0&&pointer.offset<INT64_MIN-delta))return false;
        pointer.offset+=delta;return true;
    };
    const auto recordProjection=[&](std::string_view code){
        const auto equal=code.find(" = ");
        if(equal==std::string_view::npos)return true;
        const auto result=std::string(code.substr(0,equal));
        auto rhs=trim(code.substr(equal+3));
        if(begins(rhs,"bitcast ")){
            const auto to=rhs.find(" to ");
            if(to==std::string_view::npos)return true;
            const auto source=pointers.find(operand(rhs.substr(8,to-8)));
            if(source!=pointers.end())pointers.emplace(result,source->second);
            return true;
        }
        if(!begins(rhs,"getelementptr "))return true;
        rhs=trim(rhs.substr(14));
        if(begins(rhs,"inbounds "))rhs=trim(rhs.substr(9));
        Fields fields;
        if(!tuple("!{"+std::string(rhs)+"}",fields)||fields.size()<3)return true;
        const auto source=pointers.find(operand(fields[1]));
        if(source==pointers.end())return true;
        auto location=source->second;
        std::string type=fields[0];
        const auto *layout=layoutFor(layoutFor,type);
        if(!layout||!indexOffset(location,fields[2],layout->size))return false;
        for(std::size_t n=3;n<fields.size();++n){
            layout=layoutFor(layoutFor,type);if(!layout)return false;
            if(!layout->element.empty()){
                const auto *element=layoutFor(layoutFor,layout->element);
                if(!element||!indexOffset(location,fields[n],element->size))return false;
                type=layout->element;
            }else{
                std::uint32_t member=0;
                if(!value32(fields[n],member)||member>=layout->members.size())return false;
                location.offset+=layout->members[member].second;
                type=layout->members[member].first;
            }
        }
        pointers.emplace(result,std::move(location));return true;
    };
    bool resourceUsed=false,binUsed=false,compareUsed=false;
    const auto resourceAddress=[&](const RecordPointer &pointer,std::string_view name,std::string &instruction){
        const auto stem=std::string(name),ptr=pointer.wrapper.type+" addrspace(6)*";
        instruction+="  "+stem+"recordIndexPtr = getelementptr "+pointer.wrapper.type+", "+ptr+" "+pointer.record+
            ", i32 0, i32 "+std::to_string(pointer.layout.counter!=UINT32_MAX?2:1)+"\n"+
            "  "+stem+"recordIndex = load i32, i32 addrspace(6)* "+stem+"recordIndexPtr, align 4\n";
        std::string offset=std::to_string(static_cast<std::uint32_t>(pointer.offset));
        for(std::size_t i=0;i<pointer.terms.size();++i){
            const auto &[typed,stride]=pointer.terms[i];auto v=operand(typed);
            const auto split=typed.find(' ');const auto bits=typed.substr(0,split);
            const auto index=stem+"index"+std::to_string(i);
            if(bits!="i32"){
                instruction+="  "+index+" = "+(bits=="i64"?"trunc ":"sext ")+typed+" to i32\n";v=index;
            }
            const auto product=stem+"offset"+std::to_string(i),sum=stem+"sum"+std::to_string(i);
            instruction+="  "+product+" = mul i32 "+v+", "+std::to_string(stride)+"\n"+
                "  "+sum+" = add i32 "+offset+", "+product+"\n";offset=sum;
        }
        instruction+="  "+stem+"word = lshr i32 "+offset+", 2\n"+
            "  "+stem+"address = add i32 "+stem+"recordIndex, "+stem+"word\n"+
            "  "+stem+"global = load %dx.types.Handle, %dx.types.Handle* "+atomicResource+", align 4\n"+
            "  "+stem+"handle = call %dx.types.Handle @dx.op.createHandleForLib.dx.types.Handle(i32 160, %dx.types.Handle "+stem+"global)\n"+
            "  "+stem+"resource = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle "+stem+"handle, %dx.types.ResourceProperties { i32 20492, i32 4 })\n";
        resourceUsed=true;
    };
    const auto resourceAtomic=[&](const RecordPointer &pointer,std::string_view name,std::string_view result,
        std::uint32_t operation,std::string_view value,std::string &instruction){
        resourceAddress(pointer,name,instruction);
        const std::string stem(name);
        instruction+="  "+std::string(result)+" = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle "+stem+"resource, i32 "+
            std::to_string(operation)+", i32 "+stem+"address, i32 0, i32 undef, i32 "+std::string(value)+")\n";
        binUsed=true;
    };
    const auto annotate=[&](RawCall &call,const Record &record){
        if(call.args.size()!=3)return false;
        const auto brace=call.args[2].find('{');
        Fields properties;
        std::uint32_t size=0;
        if(brace==std::string::npos||!tuple("!"+call.args[2].substr(brace),properties)||properties.size()!=2||
            !value32(properties[1],size)||size!=record.size)return false;
        properties[1]="i32 "+std::to_string(record.expanded);
        call.args[2]=call.args[2].substr(0,brace)+renderTuple(properties).substr(1);
        return true;
    };
    const Entry *active=nullptr;
    std::map<std::string,Record,std::less<>> handles;
    std::map<std::string,Wrapper,std::less<>> handleWrappers;
    std::map<std::string,unsigned,std::less<>> resourceKinds;
    std::set<std::size_t> groupInitializers;
    std::set<std::string,std::less<>> wideFunctions;
    std::string activeName;
    std::size_t activeStart=SIZE_MAX;
    std::uint64_t serial=0;
    bool barriers=false,finished=false,wideResourceUsed=false;
    for(auto &line:doc.lines){
        const auto code=rawCode(line);
        if(begins(code,"define ")){
            active=nullptr;handles.clear();handleWrappers.clear();pointers.clear();resourceKinds.clear();
            for(const auto &[name,entry]:entries)if(code.find(name+"(")!=std::string_view::npos){
                active=&entry;activeName=name;activeStart=static_cast<std::size_t>(&line-doc.lines.data());break;
            }
            continue;
        }
        if(code=="}"){active=nullptr;continue;}
        if(!active)continue;
        if(!recordProjection(code))return false;
        const auto atomic=code.find(" = atomicrmw ");
        const bool groupTarget=code.find("i64 addrspace(3)*")!=std::string_view::npos;
        if(atomic!=std::string_view::npos&&(code.find("addrspace(6)*",atomic)!=std::string_view::npos||groupTarget)){
            auto rhs=code.substr(atomic+13);
            if(begins(rhs,"volatile "))rhs=trim(rhs.substr(9));
            const auto operationEnd=rhs.find(' ');
            if(operationEnd==std::string_view::npos)return false;
            const auto operation=rhs.substr(0,operationEnd);
            static constexpr std::string_view operations[]={"add","and","or","xor","min","max","umin","umax","xchg"};
            const auto found=std::find(std::begin(operations),std::end(operations),operation);
            if(found==std::end(operations))return false;
            const auto comma=rhs.find(',',operationEnd);
            if(comma==std::string_view::npos)return false;
            const auto pointer=trim(rhs.substr(operationEnd+1,comma-operationEnd-1));
            const bool wide=begins(pointer,"i64 addrspace(6)* ")||begins(pointer,"i64 addrspace(3)* ");
            if(!wide&&!begins(pointer,"i32 addrspace(6)* "))return false;
            const auto location=pointers.find(operand(pointer));
            if(!groupTarget&&location==pointers.end())return false;
            const auto arg=trim(rhs.substr(comma+1));
            if(!begins(arg,wide?"i64 ":"i32 "))return false;
            const auto valueEnd=arg.find(' ',4);
            if(valueEnd==std::string_view::npos)return false;
            const std::string result(code.substr(0,atomic)),value(arg.substr(4,valueEnd-4)),target(pointer);
            const auto opcode=static_cast<std::uint32_t>(found-std::begin(operations));
            line.clear();
            if(wide){
                wideFunctions.insert(activeName);
                if(groupTarget)groupInitializers.insert(activeStart);
                line="  "+result+" = call i64 "+wideHelper(groupTarget?groupKind:recordKind,opcode)+"("+target+", i64 "+value+")\n";
            }
            else resourceAtomic(location->second,"%"+prefix+std::to_string(serial++)+".",result,opcode,value,line);
            continue;
        }
        const auto compare=code.find(" = cmpxchg ");
        if(compare!=std::string_view::npos&&(code.find("addrspace(6)*",compare)!=std::string_view::npos||groupTarget)){
            auto rhs=trim(code.substr(compare+11));
            while(begins(rhs,"weak ")||begins(rhs,"volatile "))
                rhs=trim(rhs.substr(begins(rhs,"weak ")?5:9));
            Fields args;
            if(!tuple("!{"+std::string(rhs)+"}",args)||args.size()!=3)return false;
            const bool wide=begins(args[0],"i64 addrspace(6)* ")||begins(args[0],"i64 addrspace(3)* ");
            const std::string scalar=wide?"i64":"i32";
            if((!wide&&!begins(args[0],"i32 addrspace(6)* "))||
                !begins(args[1],scalar+" ")||!begins(args[2],scalar+" "))return false;
            const auto location=pointers.find(operand(args[0]));
            const auto end=args[2].find(' ',4);
            if((!groupTarget&&location==pointers.end())||end==std::string::npos)return false;
            const std::string result(code.substr(0,compare)),expected=args[1].substr(4),value=args[2].substr(4,end-4);
            const auto name="%"+prefix+std::to_string(serial++)+".";
            line.clear();
            if(wide){
                wideFunctions.insert(activeName);
                if(groupTarget)groupInitializers.insert(activeStart);
                line="  "+name+"old = call i64 "+wideHelper(groupTarget?groupKind:recordKind,9)+"("+args[0]+", i64 "+value+", i64 "+expected+")\n";
            }
            else{
                resourceAddress(location->second,name,line);
                line+="  "+name+"old = call i32 @dx.op.atomicCompareExchange.i32(i32 79, %dx.types.Handle "+name+
                    "resource, i32 "+name+"address, i32 0, i32 undef, i32 "+expected+", i32 "+value+")\n";
                compareUsed=true;
            }
            line+="  "+name+"equal = icmp eq "+scalar+" "+name+"old, "+expected+"\n"+
                "  "+name+"pair = insertvalue { "+scalar+", i1 } undef, "+scalar+" "+name+"old, 0\n"+
                "  "+result+" = insertvalue { "+scalar+", i1 } "+name+"pair, i1 "+name+"equal, 1\n";
            continue;
        }
        RawCall call;
        if(!rawCall(line,call)){
            bool unsupported=false;
            if(code.find("%dx.types.NodeHandle")!=std::string_view::npos||code.find("%dx.types.NodeRecordHandle")!=std::string_view::npos)
                rawReferences(code,[&](std::string_view ref){unsupported|=handles.count(ref)!=0;});
            if(unsupported)return false;
            continue;
        }
        if(call.name=="@dx.op.annotateHandle"&&call.args.size()==3){
            const auto brace=call.args[2].find('{');
            Fields properties;
            std::uint32_t flags=0;
            if(brace!=std::string::npos&&tuple("!"+call.args[2].substr(brace),properties)&&
                properties.size()==2&&value32(properties[0],flags)&&(flags&0x1000u))
                resourceKinds[call.result]=flags&255u;
        }
        if(call.name=="@dx.op.atomicBinOp.i64"||call.name=="@dx.op.atomicCompareExchange.i64"){
            const bool cmp=call.name=="@dx.op.atomicCompareExchange.i64";
            std::uint32_t opcode=9;
            if(call.args.size()!=7||call.result.empty()||
                (!cmp&&(!value32(call.args[2],opcode)||opcode>=9)))return false;
            const auto kind=resourceKinds.find(operand(call.args[1]));
            if(kind==resourceKinds.end())return false;
            const auto target=kind->second;
            if(target!=11&&target!=12&&target!=10&&target!=1&&target!=2&&target!=3&&target!=6&&target!=7)return false;
            const unsigned base=cmp?2:3;
            line="  "+call.result+" = call i64 "+wideHelper(target,opcode)+"("+call.args[1]+", "+call.args[base]+", "+
                call.args[base+1]+", "+call.args[base+2]+", "+call.args[6]+(cmp?", "+call.args[5]:"")+")\n";
            projectedFunctions.insert(call.name);wideResourceUsed=true;wideFunctions.insert(activeName);continue;
        }
        if(call.name=="@dx.op.createNodeOutputHandle"||call.name=="@dx.op.createNodeInputRecordHandle"){
            if(call.args.size()!=2||call.result.empty())return false;
            std::uint32_t index=0;
            const auto &list=call.name=="@dx.op.createNodeOutputHandle"?active->outputs:active->inputs;
            if(!value32(call.args[1],index)||index>=list.size())return false;
            if(list[index].expanded)handles[call.result]=list[index];
            continue;
        }
        if(call.args.size()<2)continue;
        const auto handle=operand(call.args[1]);
        const auto found=handles.find(handle);
        if(found==handles.end())continue;
        const auto record=found->second;
        if(call.name=="@dx.op.annotateNodeHandle"||call.name=="@dx.op.annotateNodeRecordHandle"){
            if(call.result.empty()||!annotate(call,record))return false;
            handles[call.result]=record;
            line=rawRender(call,call.args,call.result,true);
        }else if(call.name=="@dx.op.indexNodeHandle"||call.name=="@dx.op.allocateNodeOutputRecords"){
            if(call.result.empty())return false;
            handles[call.result]=record;
        }else if(begins(call.name,"@dx.op.getNodeRecordPtr.")){
            constexpr std::string_view suffix=" addrspace(6)*";
            if(call.args.size()!=3||call.result.empty()||call.type.size()<=suffix.size()||
                call.type.substr(call.type.size()-suffix.size())!=suffix)return false;
            const auto type=call.type.substr(0,call.type.size()-suffix.size());
            const auto wrapper=wrapperFor(record,type);
            if(wrapper.type.empty())return false;
            handleWrappers[handle]=wrapper;
            const auto pointer="%"+prefix+std::to_string(serial++)+".record";
            auto projected=call;projected.type=wrapper.type+std::string(suffix);projected.name=wrapper.function;
            line=rawRender(projected,call.args,pointer,false)+"  "+call.result+
                " = getelementptr "+wrapper.type+", "+projected.type+" "+pointer+", i32 0, i32 0";
            pointers.emplace(call.result,RecordPointer{pointer,wrapper,record,0,{}});
            projectedFunctions.insert(call.name);
        }else if(call.name=="@dx.op.barrierByNodeRecordHandle"){
            std::uint32_t semantics=0;
            if(call.args.size()!=3||!value32(call.args[2],semantics)||(semantics&~7u))return false;
            const auto mode=(semantics&1u)|(semantics&4u?2u:semantics&2u?4u:0u);
            if(!mode)return false;
            line="  call void @dx.op.barrier(i32 80, i32 "+std::to_string(mode)+")";barriers=true;
            projectedFunctions.insert(call.name);
        }else if(call.name=="@dx.op.finishedCrossGroupSharing"){
            if(call.args.size()!=2||call.result.empty()||record.counter==UINT32_MAX)return false;
            const auto prior=handleWrappers.find(handle);
            const auto wrapper=prior!=handleWrappers.end()?prior->second:wrapperFor(record,"["+std::to_string((std::uint64_t(record.size)+3)/4)+" x i32]");
            if(wrapper.type.empty())return false;
            const auto name="%"+prefix+std::to_string(serial++)+".";
            const auto ptr=wrapper.type+" addrspace(6)*";
            line="  "+name+"record = call "+ptr+" "+wrapper.function+"(i32 239, "+call.args[1]+", i32 0)\n"+
                "  "+name+"reset = atomicrmw xchg i32 addrspace(3)* "+flag+", i32 0 seq_cst\n"+
                "  call void @dx.op.barrier(i32 80, i32 11)\n"+
                "  "+name+"tid = call i32 @dx.op.flattenedThreadIdInGroup.i32(i32 96)\n"+
                "  "+name+"leader = icmp eq i32 "+name+"tid, 0\n"+
                "  "+name+"delta = select i1 "+name+"leader, i32 -1, i32 0\n";
            resourceAtomic(RecordPointer{name+"record",wrapper,record,record.counter,{}},name,
                name+"previous",0,name+"delta",line);
            line+="  "+name+"one = icmp eq i32 "+name+"previous, 1\n"+
                "  "+name+"last = and i1 "+name+"leader, "+name+"one\n"+
                "  "+name+"bit = zext i1 "+name+"last to i32\n"+
                "  "+name+"combine = atomicrmw or i32 addrspace(3)* "+flag+", i32 "+name+"bit seq_cst\n"+
                "  call void @dx.op.barrier(i32 80, i32 11)\n"+
                "  "+name+"value = load i32, i32 addrspace(3)* "+flag+", align 4\n"+
                "  "+call.result+" = icmp ne i32 "+name+"value, 0";
            barriers=true;finished=true;
            projectedFunctions.insert(call.name);
        }else if(call.name!="@dx.op.outputComplete"&&call.name!="@dx.op.getInputRecordCount"&&
            call.name!="@dx.op.nodeOutputIsValid")return false;
    }
    if(finished)declarations.push_back(flag+" = internal addrspace(3) global i32 undef, align 4");
    const bool wideUsed=!wideOperations.empty(),wideGroupUsed=!groupInitializers.empty();
    requiresInline=wideUsed;
    if(!changed&&!wideUsed)return true;
    const bool wideDeviceUsed=std::any_of(wideOperations.begin(),wideOperations.end(),[&](const auto &operation){
        return operation.first.first!=groupKind;
    });
    const auto declare=[&](std::string signature){
        if(original.find("declare "+signature.substr(0,signature.find('(')))==std::string_view::npos)
            declarations.push_back("declare "+std::move(signature));
    };
    if(wideGroupUsed)declarations.push_back(groupLock+" = external addrspace(3) global i32, align 4");
    if(wideUsed){
        declare("i1 @dx.op.waveAnyTrue(i32, i1) convergent nounwind");
        declare("i32 @dx.op.waveGetLaneIndex(i32) nounwind readnone");
        declare("i32 @dx.op.waveActiveOp.i32(i32, i32, i8, i8) convergent nounwind");
        barriers=true;
    }
    if(resourceUsed||wideDeviceUsed){
        if(original.find("%dx.types.Handle = type")==std::string_view::npos)
            declarations.push_back("%dx.types.Handle = type { i8* }");
        if(original.find("%dx.types.ResourceProperties = type")==std::string_view::npos)
            declarations.push_back("%dx.types.ResourceProperties = type { i32, i32 }");
        if(resourceUsed){
            declarations.push_back(atomicType+" = type { i32 }");
            declarations.push_back(atomicResource+" = external constant %dx.types.Handle, align 4");
        }
        if(wideDeviceUsed){
            declarations.push_back(wideLockType+" = type { i32 }");
            declarations.push_back(wideLock+" = external constant %dx.types.Handle, align 4");
        }
        declare("%dx.types.Handle @dx.op.createHandleForLib.dx.types.Handle(i32, %dx.types.Handle) nounwind readonly");
        declare("%dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties) nounwind readnone");
        if(binUsed||wideDeviceUsed)declare("i32 @dx.op.atomicBinOp.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32) nounwind");
        if(compareUsed)declare("i32 @dx.op.atomicCompareExchange.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32) nounwind");
        if(wideResourceUsed){
            bool raw=false,typed=false,texture=false;
            for(const auto &[key,name]:wideOperations){
                const auto kind=key.first;
                raw|=kind==11||kind==12;
                typed|=kind==10;
                texture|=kind==1||kind==2||kind==3||kind==6||kind==7;
            }
            if(raw){
                if(original.find("%dx.types.ResRet.i64 = type")==std::string_view::npos)
                    declarations.push_back("%dx.types.ResRet.i64 = type { i64, i64, i64, i64, i32 }");
                declare("%dx.types.ResRet.i64 @dx.op.rawBufferLoad.i64(i32, %dx.types.Handle, i32, i32, i8, i32) nounwind readonly");
                declare("void @dx.op.rawBufferStore.i64(i32, %dx.types.Handle, i32, i32, i64, i64, i64, i64, i8, i32) nounwind");
            }
            if(typed||texture){
                if(original.find("%dx.types.ResRet.i32 = type")==std::string_view::npos)
                    declarations.push_back("%dx.types.ResRet.i32 = type { i32, i32, i32, i32, i32 }");
                if(typed){
                    declare("%dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32, %dx.types.Handle, i32, i32) nounwind readonly");
                    declare("void @dx.op.bufferStore.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i8) nounwind");
                }
                if(texture){
                    declare("%dx.types.ResRet.i32 @dx.op.textureLoad.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i32) nounwind readonly");
                    declare("void @dx.op.textureStore.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i32, i8) nounwind");
                }
            }
        }
        Fields resources(4,"null"),resourceKeys,uavs;
        std::string resourceNode;
        if(doc.get("!dx.resources",resourceKeys)){
            if(resourceKeys.size()!=1||!doc.get(resourceKeys[0],resources)||resources.size()!=4)return false;
            resourceNode=resourceKeys[0];
        }
        if(resources[1]!="null"&&!doc.get(resources[1],uavs))return false;
        std::uint32_t nextId=0;
        for(const auto &key:uavs){
            Fields row;std::uint32_t id=0;
            if(!doc.get(key,row)||row.size()!=11||!value32(row[0],id)||id==UINT32_MAX)return false;
            nextId=std::max(nextId,id+1);
            if(wideResourceUsed){
                row[7]="i1 true";
                if(row[10]!="null"){
                    Fields properties,projected;
                    if(!doc.get(row[10],properties)||properties.size()%2)return false;
                    for(std::size_t i=0;i<properties.size();i+=2){
                        std::uint32_t tag=0;if(!value32(properties[i],tag))return false;
                        if(tag!=3){projected.push_back(properties[i]);projected.push_back(properties[i+1]);}
                    }
                    if(projected!=properties)row[10]=projected.empty()?"null":doc.add(projected);
                }
                doc.set(key,row);
            }
        }
        const auto addResource=[&](const std::string &type,const std::string &global,const char *name,
            std::uint32_t space,std::uint32_t kind,const std::string &properties){
            if(nextId==UINT32_MAX)return false;
            uavs.push_back(doc.add({"i32 "+std::to_string(nextId++),
                type+"* bitcast (%dx.types.Handle* "+global+" to "+type+"*)",
                std::string("!\"")+name+"\"","i32 "+std::to_string(static_cast<std::int32_t>(space)),
                "i32 0","i32 1","i32 "+std::to_string(kind),"i1 true","i1 false","i1 false",properties}));
            return true;
        };
        if(resourceUsed&&!addResource(atomicType,atomicResource,"ASB_WorkGraphRecord",
            workGraphRecordSpace,12,doc.add({"i32 1","i32 4"})))return false;
        if(wideDeviceUsed&&!addResource(wideLockType,wideLock,"ASB_WorkGraphAtomic64Lock",atomic64LockSpace,11,"null"))return false;
        if(resources[1]=="null")resources[1]=doc.add(uavs);else doc.set(resources[1],uavs);
        if(resourceNode.empty()){resourceNode=doc.add(resources);doc.set("!dx.resources",{resourceNode});}
        else doc.set(resourceNode,resources);
        for(const auto &key:entryNames){
            Fields entry;
            if(!doc.get(key,entry)||entry.size()!=5)return false;
            if(entry[0]=="null"){entry[3]=resourceNode;doc.set(key,entry);}
        }
        if(wideResourceUsed)for(auto &line:doc.lines){
            RawCall call;
            if(!rawCall(line,call)||call.name!="@dx.op.annotateHandle"||call.args.size()!=3)continue;
            const auto brace=call.args[2].find('{');
            Fields properties;std::uint32_t flags=0;
            if(brace==std::string::npos||!tuple("!"+call.args[2].substr(brace),properties)||
                properties.size()!=2||!value32(properties[0],flags)||!(flags&0x1000u))continue;
            properties[0]="i32 "+std::to_string(flags|0x4000u);
            call.args[2]=call.args[2].substr(0,brace)+renderTuple(properties).substr(1);
            line=rawRender(call,call.args,call.result,true);
        }
    }
    for(const auto &[key,name]:wideOperations){
        const auto [kind,operation]=key;
        const bool group=kind==groupKind,pointer=group||kind==recordKind;
        std::string definition="define internal i64 "+name+"("+
            (pointer?"i64 addrspace("+std::to_string(group?3:6)+")* %ptr":"%dx.types.Handle %resource, i32 %x, i32 %y, i32 %z")+
            ", i64 %input"+(operation==9?", i64 %compare":"")+") alwaysinline {\nentry:\n";
        if(!group)definition+="  %lockGlobal = load %dx.types.Handle, %dx.types.Handle* "+wideLock+", align 4\n"+
            "  %rawlock = call %dx.types.Handle @dx.op.createHandleForLib.dx.types.Handle(i32 160, %dx.types.Handle %lockGlobal)\n"+
            "  %lock = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %rawlock, %dx.types.ResourceProperties { i32 20491, i32 0 })\n";
        std::string load,store;
        atomic64Access(kind,load,store);
        emitAtomic64Loop(definition,operation,false,group?std::string_view(groupLock):std::string_view{},load,store);
        declarations.push_back(std::move(definition));
    }
    if(barriers&&original.find("declare void @dx.op.barrier(")==std::string_view::npos)
        declarations.push_back("declare void @dx.op.barrier(i32, i32) nounwind");
    if(finished&&original.find("declare i32 @dx.op.flattenedThreadIdInGroup.i32(")==std::string_view::npos)
        declarations.push_back("declare i32 @dx.op.flattenedThreadIdInGroup.i32(i32) nounwind readnone");
    if(wideUsed){
        const auto required=(1ull<<19)|(1ull<<20),obsolete=(1ull<<27)|(1ull<<28)|(1ull<<32);
        bool remaining=false;
        for(const auto &line:doc.lines){
            const auto code=rawCode(line);
            if(begins(code,"declare "))continue;
            if(code.find("@dx.op.atomicBinOp.i64(")!=std::string_view::npos||
                code.find("@dx.op.atomicCompareExchange.i64(")!=std::string_view::npos||
                ((code.find(" = atomicrmw ")!=std::string_view::npos||code.find(" = cmpxchg ")!=std::string_view::npos)&&
                 (code.find("i64 addrspace(3)*")!=std::string_view::npos||code.find("i64 addrspace(6)*")!=std::string_view::npos)))
                remaining=true;
        }
        for(const auto &key:entryNames){
            Fields entry,properties;
            if(!doc.get(key,entry)||entry.size()!=5)return false;
            const auto at=entry[0].find('@');
            const bool aggregate=entry[0]=="null";
            if(!aggregate&&(at==std::string::npos||!wideFunctions.count(entry[0].substr(at))))continue;
            if(entry[4]!="null"&&!doc.get(entry[4],properties))return false;
            const auto index=findTag(properties,0);
            std::uint64_t flags=0;
            if(index!=SIZE_MAX&&!value64(properties[index],flags))return false;
            flags=(remaining&&aggregate?flags:flags&~obsolete)|required;
            if(index==SIZE_MAX)properties.insert(properties.begin(),{"i32 0","i64 "+std::to_string(flags)});
            else properties[index]="i64 "+std::to_string(flags);
            if(entry[4]=="null"){entry[4]=doc.add(properties);doc.set(key,entry);}
            else doc.set(entry[4],properties);
        }
    }
    for(const auto &name:projectedFunctions){
        const auto invocation=name+"(";
        const bool retained=std::any_of(doc.lines.begin(),doc.lines.end(),[&](const auto &line){
            return !begins(rawCode(line),"declare ")&&line.find(invocation)!=std::string::npos;
        });
        if(!retained)for(auto &line:doc.lines)
            if(begins(rawCode(line),"declare ")&&line.find(invocation)!=std::string::npos)line.clear();
    }
    bool inserted=false,initialize=false;
    const auto initializeGroup=[&]{
        variant+="  %"+prefix+"initialize = atomicrmw xchg i32 addrspace(3)* "+groupLock+", i32 0 seq_cst\n"
            "  call void @dx.op.barrier(i32 80, i32 9)\n";
        initialize=false;
    };
    for(std::size_t i=0;i<doc.lines.size();++i){
        const auto &line=doc.lines[i];
        const auto code=rawCode(line);
        if(!inserted&&begins(rawCode(line),"define ")){
            for(const auto &declaration:declarations){variant+=declaration;variant+='\n';}
            inserted=true;
        }
        if(initialize&&!code.empty()&&code.back()!=':')initializeGroup();
        variant+=line;variant+='\n';
        if(initialize&&!code.empty()&&code.back()==':')initializeGroup();
        if(groupInitializers.count(i))initialize=true;
    }
    return inserted&&!initialize;
}

bool legalizeDoubleArithmeticModule(std::string_view original,std::string &variant)
{
    variant.clear();
    if(original.find("double")==std::string_view::npos)return false;
    ModuleText doc(original);
    std::string prefix="asb.fp64.";
    while(original.find(prefix)!=std::string_view::npos)prefix+="x";
    const auto constant=[](std::string_view source,std::string &bits){
        source=trim(source);
        if(source.empty())return false;
        if(source.front()=='%'||source=="undef"){bits=std::string(source);return true;}
        std::uint64_t value=0;
        if(!rawFloatingBits(source,value))return false;
        bits=std::to_string(value);return true;
    };
    const auto projectTypes=[&](std::string_view code,std::string &output){
        output.clear();bool quoted=false,escaped=false,changed=false;
        for(std::size_t n=0;n<code.size();){
            const char ch=code[n];
            if(quoted){
                output+=ch;++n;
                if(escaped)escaped=false;
                else if(ch=='\\')escaped=true;
                else if(ch=='"')quoted=false;
                continue;
            }
            if(ch=='"'){quoted=true;output+=ch;++n;continue;}
            const bool left=n==0||std::string_view(" \t([{<,=:").find(code[n-1])!=std::string_view::npos;
            const bool right=code.size()-n==6||(code.size()-n>6&&
                std::string_view(" \t])}>,*").find(code[n+6])!=std::string_view::npos);
            if(left&&right&&begins(code.substr(n),"double")){
                output+="i64";n+=6;changed=true;
                const auto start=n;
                while(n<code.size()&&(code[n]==' '||code[n]=='\t'))++n;
                if(n<code.size()&&((code[n]>='0'&&code[n]<='9')||code[n]=='-'||code[n]=='+')){
                    const auto begin=n;
                    while(n<code.size()&&std::string_view(" \t,)]}").find(code[n])==std::string_view::npos)++n;
                    std::string bits;
                    if(!constant(code.substr(begin,n-begin),bits))return false;
                    output+=code.substr(start,begin-start);output+=bits;
                }else output+=code.substr(start,n-start);
                continue;
            }
            output+=ch;++n;
        }
        return changed;
    };
    constexpr std::string_view ftz="\"fp32-denorm-mode\"=\"ftz\"";
    std::set<std::string> flushAttributes;
    for(const auto &line:doc.lines){
        const auto code=rawCode(line);
        if(!begins(code,"attributes #")||code.find(ftz)==std::string_view::npos)continue;
        const auto end=code.find(" = ");
        if(end!=std::string_view::npos)flushAttributes.emplace(code.substr(11,end-11));
    }
    bool flushFloat=false;
    const bool haveCBufferIntegerType=original.find("%dx.types.CBufRet.i32 = type")!=std::string_view::npos;
    const bool haveCBufferIntegerLoad=original.find("declare %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(")!=std::string_view::npos;
    const bool haveRawIntegerType=original.find("%dx.types.ResRet.i64 = type")!=std::string_view::npos;
    const bool haveRawIntegerLoad=original.find("declare %dx.types.ResRet.i64 @dx.op.rawBufferLoad.i64(")!=std::string_view::npos;
    const bool haveRawIntegerStore=original.find("declare void @dx.op.rawBufferStore.i64(")!=std::string_view::npos;
    std::set<std::string> splitValues,cbufferValues;
    std::map<std::string,std::string,std::less<>> newDeclarations;
    const auto require=[&](std::string symbol,std::string declaration){
        const auto needle=symbol+"(";
        if(std::any_of(doc.lines.begin(),doc.lines.end(),[&](const auto &line){
            const auto code=rawCode(line);return begins(code,"declare ")&&code.find(needle)!=std::string_view::npos;
        }))return;
        newDeclarations.emplace(std::move(symbol),std::move(declaration));
    };
    bool waveBallotType=false;
    std::size_t serial=0;
    bool changed=false;
    for(auto &line:doc.lines){
        const auto code=rawCode(line);
        if(code.empty()||begins(code,"target ")||begins(code,"attributes "))continue;
        if(begins(code,"define ")){
            flushFloat=code.find(ftz)!=std::string_view::npos;
            const auto at=code.rfind(" #");
            if(at!=std::string_view::npos){
                auto tag=code.substr(at+1);const auto end=tag.find_first_of(" \t{");
                flushFloat|=flushAttributes.count(std::string(tag.substr(0,end)))!=0;
            }
        }else if(code=="}")flushFloat=false;
        if(begins(code,"declare ")&&
            (code.find("@dx.op.makeDouble.f64(")!=std::string_view::npos||
             code.find("@dx.op.cbufferLoad.f64(")!=std::string_view::npos||
             code.find("@dx.op.splitDouble.f64(")!=std::string_view::npos||
             code.find("@dx.op.unary.f64(")!=std::string_view::npos||
             code.find("@dx.op.binary.f64(")!=std::string_view::npos||
             code.find("@dx.op.tertiary.f64(")!=std::string_view::npos||
             code.find("@dx.op.bitcastI64toF64")!=std::string_view::npos||
             code.find("@dx.op.bitcastF64toI64")!=std::string_view::npos||
             code.find("@dx.op.legacyDoubleToFloat")!=std::string_view::npos||
             code.find("@dx.op.legacyDoubleToSInt32")!=std::string_view::npos||
             code.find("@dx.op.legacyDoubleToUInt32")!=std::string_view::npos||
             code.find("@dx.op.waveReadLaneAt.f64(")!=std::string_view::npos||
             code.find("@dx.op.waveReadLaneFirst.f64(")!=std::string_view::npos||
             code.find("@dx.op.quadReadLaneAt.f64(")!=std::string_view::npos||
             code.find("@dx.op.quadOp.f64(")!=std::string_view::npos||
             code.find("@dx.op.waveActiveOp.f64(")!=std::string_view::npos||
             code.find("@dx.op.wavePrefixOp.f64(")!=std::string_view::npos||
             code.find("@dx.op.waveMultiPrefixOp.f64(")!=std::string_view::npos||
             code.find("@dx.op.waveActiveAllEqual.f64(")!=std::string_view::npos||
             code.find("@dx.op.waveMatch.f64(")!=std::string_view::npos)){
            line.clear();continue;
        }
        if(code=="%dx.types.splitdouble = type { i32, i32 }"){line.clear();continue;}
        if(code=="%dx.types.CBufRet.f64 = type { double, double }"){
            line=haveCBufferIntegerType?"":"%dx.types.CBufRet.i32 = type { i32, i32, i32, i32 }";continue;
        }
        if(code=="%dx.types.ResRet.f64 = type { double, double, double, double, i32 }"){
            line=haveRawIntegerType?"":"%dx.types.ResRet.i64 = type { i64, i64, i64, i64, i32 }";continue;
        }
        if(begins(code,"declare %dx.types.ResRet.f64 @dx.op.rawBufferLoad.f64(")){
            line=haveRawIntegerLoad?"":"declare %dx.types.ResRet.i64 @dx.op.rawBufferLoad.i64"+std::string(code.substr(code.find('(')));
            continue;
        }
        if(begins(code,"declare void @dx.op.rawBufferStore.f64(")){
            if(haveRawIntegerStore)line.clear();
            else{
                line=std::string(code);const auto at=line.find("@dx.op.rawBufferStore.f64");line.replace(at,std::string_view("@dx.op.rawBufferStore.f64").size(),"@dx.op.rawBufferStore.i64");
                for(std::size_t pos=0;(pos=line.find("double",pos))!=std::string::npos;){line.replace(pos,6,"i64");pos+=3;}
            }
            continue;
        }
        if(begins(code,"declare %dx.types.CBufRet.f64 @dx.op.cbufferLoadLegacy.f64(")){
            if(haveCBufferIntegerLoad)line.clear();
            else{
                line="declare %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32"+std::string(code.substr(code.find('(')));
            }
            continue;
        }
        const auto stem="%"+prefix+std::to_string(serial++)+".";
        std::string replacement;
        const auto emit=[&](const std::string &name,const std::string &expression){
            const auto value=stem+name;
            replacement+="  "+value+" = "+expression+"\n";
            return value;
        };
        const auto finish=[&](const std::string &name,const std::string &expression){
            replacement+="  "+name+" = "+expression;
            line=std::move(replacement);changed=true;
        };
        RawCall c{};
        if(rawCall(code,c)){
            if(c.name=="@dx.op.waveReadLaneAt.f64"||c.name=="@dx.op.waveReadLaneFirst.f64"||
               c.name=="@dx.op.quadReadLaneAt.f64"||c.name=="@dx.op.quadOp.f64"){
                std::string bits;std::uint32_t op=0;
                if(c.type!="double"||c.args.size()<2||!value32(c.args[0],op)||
                    !begins(c.args[1],"double ")||!constant(std::string_view(c.args[1]).substr(7),bits))return false;
                const auto operation=c.name.substr(0,c.name.size()-3)+"i32";
                std::string args,types;
                if(op==118){if(c.args.size()!=2)return false;}
                else if(op==117||op==122||op==123){
                    if(c.args.size()!=3)return false;
                    args=", "+c.args[2];types=op==123?", i8":", i32";
                }else return false;
                require(operation,"declare i32 "+operation+"(i32, i32"+types+") nounwind");
                const auto result=emitDoubleWaveMove(emit,bits,operation,op,args);
                finish(c.result,"or i64 "+result+", 0");continue;
            }
            if(c.name=="@dx.op.waveActiveOp.f64"||c.name=="@dx.op.wavePrefixOp.f64"||c.name=="@dx.op.waveMultiPrefixOp.f64"){
                std::uint32_t op=0,kind=0,sign=0;std::string bits,group;
                if(c.type!="double"||c.args.size()<4||!value32(c.args[0],op)||
                    !begins(c.args[1],"double ")||!constant(std::string_view(c.args[1]).substr(7),bits))return false;
                if(op==166){
                    if(c.args.size()!=8||!begins(c.args[2],"i32 ")||!value8(c.args[6],kind)||!value8(c.args[7],sign))return false;
                    group=c.args[2].substr(4);
                    if(kind==4)kind=1;else if(kind!=0)return false;
                }else{
                    if((op!=119&&op!=121)||c.args.size()!=4||!value8(c.args[2],kind)||!value8(c.args[3],sign)||
                        kind>3||(op==121&&kind>1))return false;
                }
                if(sign!=0)return false;
                waveBallotType=true;
                require("@dx.op.waveActiveBallot","declare %dx.types.fouri32 @dx.op.waveActiveBallot(i32, i1) nounwind");
                require("@dx.op.waveGetLaneIndex","declare i32 @dx.op.waveGetLaneIndex(i32) nounwind readnone");
                require("@dx.op.unaryBits.i32","declare i32 @dx.op.unaryBits.i32(i32, i32) nounwind readnone");
                require("@dx.op.waveReadLaneAt.i32","declare i32 @dx.op.waveReadLaneAt.i32(i32, i32, i32) nounwind");
                const auto result=emitDoubleWaveScan(emit,bits,kind,op!=119,group);
                finish(c.result,"or i64 "+result+", 0");continue;
            }
            if(c.name=="@dx.op.waveActiveAllEqual.f64"||c.name=="@dx.op.waveMatch.f64"){
                std::uint32_t op=0;std::string bits;
                if(c.args.size()!=2||!value32(c.args[0],op)||(op!=115&&op!=165)||
                    !begins(c.args[1],"double ")||!constant(std::string_view(c.args[1]).substr(7),bits))return false;
                require("@dx.op.waveGetLaneIndex","declare i32 @dx.op.waveGetLaneIndex(i32) nounwind readnone");
                const auto key=emitDoubleWaveKey(integerEmitter(emit,"key."),bits);
                const auto [lo,hi]=splitDoubleBits(integerEmitter(emit,"split."),key);
                if(op==115){
                    if(c.type!="i1")return false;
                    require("@dx.op.waveActiveAllEqual.i32","declare i1 @dx.op.waveActiveAllEqual.i32(i32, i32) nounwind");
                    const auto low=emit("low","call i1 @dx.op.waveActiveAllEqual.i32(i32 115, i32 "+lo+")");
                    const auto high=emit("high","call i1 @dx.op.waveActiveAllEqual.i32(i32 115, i32 "+hi+")");
                    finish(c.result,"and i1 "+low+", "+high);
                }else{
                    if(c.type!="%dx.types.fouri32")return false;
                    waveBallotType=true;
                    require("@dx.op.waveMatch.i32","declare %dx.types.fouri32 @dx.op.waveMatch.i32(i32, i32) nounwind");
                    const auto low=emit("low","call %dx.types.fouri32 @dx.op.waveMatch.i32(i32 165, i32 "+lo+")");
                    const auto high=emit("high","call %dx.types.fouri32 @dx.op.waveMatch.i32(i32 165, i32 "+hi+")");
                    const auto lowMask=emit("lowMask","extractvalue %dx.types.fouri32 "+low+", 0");
                    const auto highMask=emit("highMask","extractvalue %dx.types.fouri32 "+high+", 0");
                    const auto matched=emit("matched","and i32 "+lowMask+", "+highMask);
                    const auto first=emit("first","insertvalue %dx.types.fouri32 undef, i32 "+matched+", 0");
                    const auto second=emit("second","insertvalue %dx.types.fouri32 "+first+", i32 0, 1");
                    const auto third=emit("third","insertvalue %dx.types.fouri32 "+second+", i32 0, 2");
                    finish(c.result,"insertvalue %dx.types.fouri32 "+third+", i32 0, 3");
                }
                continue;
            }
            if(c.name=="@dx.op.rawBufferLoad.f64"){
                std::uint32_t op=0;
                if(c.type!="%dx.types.ResRet.f64"||c.args.size()!=6||!value32(c.args[0],op)||op!=139)return false;
                c.type="%dx.types.ResRet.i64";c.name="@dx.op.rawBufferLoad.i64";
                line=rawRender(c,c.args,c.result,true);changed=true;continue;
            }
            if(c.name=="@dx.op.rawBufferStore.f64"){
                std::uint32_t op=0;
                if(c.type!="void"||c.args.size()!=10||!value32(c.args[0],op)||op!=140)return false;
                for(unsigned n=4;n<8;++n){
                    std::string bits;
                    if(!begins(c.args[n],"double ")||!constant(std::string_view(c.args[n]).substr(7),bits))return false;
                    c.args[n]="i64 "+bits;
                }
                c.name="@dx.op.rawBufferStore.i64";line=rawRender(c,c.args,c.result,true);changed=true;continue;
            }
            if(c.name=="@dx.op.cbufferLoad.f64"){
                std::uint32_t op=0,alignment=0;
                if(c.type!="double"||c.args.size()!=4||!value32(c.args[0],op)||op!=58||
                    !begins(c.args[2],"i32 ")||!value32(c.args[3],alignment)||!alignment)return false;
                require("@dx.op.cbufferLoad.i32","declare i32 @dx.op.cbufferLoad.i32(i32, %dx.types.Handle, i32, i32) nounwind readonly");
                const auto offset=c.args[2].substr(4);
                const auto highOffsetRaw=emit("highOffsetRaw","add i32 "+offset+", 4");
                const auto wrapped=emit("wrapped","icmp ugt i32 "+offset+", 4294967291");
                const auto highOffset=emit("highOffset","select i1 "+wrapped+", i32 4294967295, i32 "+highOffsetRaw);
                const auto call="call i32 @dx.op.cbufferLoad.i32(i32 58, "+c.args[1]+", i32 ";
                const auto align=", i32 "+std::to_string(std::min(alignment,4u))+")";
                const auto low=emit("low",call+offset+align);
                const auto high=emit("high",call+highOffset+align);
                const auto lo=emit("lo","zext i32 "+low+" to i64");
                const auto hi=emit("hi","zext i32 "+high+" to i64");
                const auto shifted=emit("shifted","shl i64 "+hi+", 32");
                finish(c.result,"or i64 "+lo+", "+shifted);continue;
            }
            if(c.name=="@dx.op.cbufferLoadLegacy.f64"){
                std::uint32_t op=0;
                if(c.type!="%dx.types.CBufRet.f64"||c.args.size()!=3||!value32(c.args[0],op)||op!=59)return false;
                c.type="%dx.types.CBufRet.i32";c.name="@dx.op.cbufferLoadLegacy.i32";
                cbufferValues.insert(c.result);
                line=rawRender(c,c.args,c.result,true);changed=true;continue;
            }
            if(c.name=="@dx.op.unary.f64"){
                std::uint32_t op=0;std::string bits;
                if(c.type!="double"||c.args.size()!=2||!value32(c.args[0],op)||
                    !begins(c.args[1],"double ")||!constant(std::string_view(c.args[1]).substr(7),bits))return false;
                if(op==6)finish(c.result,"and i64 "+bits+", 9223372036854775807");
                else if(op==7){
                    const auto negative=emit("negative","icmp slt i64 "+bits+", 0");
                    const auto magnitude=emit("magnitude","and i64 "+bits+", 9223372036854775807");
                    const auto nan=emit("nan","icmp ugt i64 "+magnitude+", 9218868437227405312");
                    const auto invalid=emit("invalid","or i1 "+negative+", "+nan);
                    const auto above=emit("above","icmp ugt i64 "+magnitude+", 4607182418800017408");
                    const auto bounded=emit("bounded","select i1 "+above+", i64 4607182418800017408, i64 "+bits);
                    finish(c.result,"select i1 "+invalid+", i64 0, i64 "+bounded);
                }else return false;
                continue;
            }
            if(c.name=="@dx.op.binary.f64"){
                std::uint32_t op=0;std::string a,b;
                if(c.type!="double"||c.args.size()!=3||!value32(c.args[0],op)||(op!=35&&op!=36)||
                    !begins(c.args[1],"double ")||!begins(c.args[2],"double ")||
                    !constant(std::string_view(c.args[1]).substr(7),a)||!constant(std::string_view(c.args[2]).substr(7),b))return false;
                const auto result=emitDoubleMinMax(emit,a,b,op==35);
                finish(c.result,"or i64 "+result+", 0");continue;
            }
            if(begins(c.name,"@dx.op.legacyDoubleToFloat")){
                std::uint32_t op=0;std::string bits;
                if(c.type!="float"||c.args.size()!=2||!value32(c.args[0],op)||op!=132||
                    !begins(c.args[1],"double ")||!constant(std::string_view(c.args[1]).substr(7),bits))return false;
                const auto result=emitDoubleToFloat(emit,bits,32,flushFloat);
                finish(c.result,"bitcast i32 "+result+" to float");continue;
            }
            if(c.name=="@dx.op.tertiary.f64"){
                std::uint32_t op=0;std::array<std::string,3> bits;
                if(c.type!="double"||c.args.size()!=4||!value32(c.args[0],op)||(op!=46&&op!=47))return false;
                for(unsigned n=0;n<3;++n)if(!begins(c.args[n+1],"double ")||
                    !constant(std::string_view(c.args[n+1]).substr(7),bits[n]))return false;
                const auto a=decodeIntegerFloat(emit,"a",bits[0],64,52);
                const auto b=decodeIntegerFloat(emit,"b",bits[1],64,52);
                const auto addend=decodeIntegerFloat(emit,"c",bits[2],64,52);
                const auto result=emitWideFloatProduct(emit,a,b,&addend);
                finish(c.result,"or i64 "+result+", 0");continue;
            }
            if(begins(c.name,"@dx.op.legacyDoubleToSInt32")||begins(c.name,"@dx.op.legacyDoubleToUInt32")){
                std::uint32_t op=0;std::string bits;
                if(c.type!="i32"||c.args.size()!=2||!value32(c.args[0],op)||(op!=133&&op!=134)||
                    !begins(c.args[1],"double ")||!constant(std::string_view(c.args[1]).substr(7),bits))return false;
                const auto result=emitDoubleToInteger(emit,bits,32,op==133);
                finish(c.result,"trunc i64 "+result+" to i32");continue;
            }
            if(begins(c.name,"@dx.op.bitcastI64toF64")||begins(c.name,"@dx.op.bitcastF64toI64")){
                std::uint32_t op=0;std::string bits;
                if(c.args.size()!=2||!value32(c.args[0],op)||(op!=128&&op!=129))return false;
                if(op==128){if(!begins(c.args[1],"i64 "))return false;bits=c.args[1].substr(4);}
                else if(!begins(c.args[1],"double ")||!constant(std::string_view(c.args[1]).substr(7),bits))return false;
                finish(c.result,"or i64 "+bits+", 0");continue;
            }
            if(c.name=="@dx.op.makeDouble.f64"){
                std::uint32_t op=0;
                if(c.type!="double"||c.args.size()!=3||!value32(c.args[0],op)||op!=101||
                    !begins(c.args[1],"i32 ")||!begins(c.args[2],"i32 "))return false;
                const auto lo=emit("lo","zext "+c.args[1]+" to i64");
                const auto hi=emit("hi","zext "+c.args[2]+" to i64");
                const auto high=emit("high","shl i64 "+hi+", 32");
                finish(c.result,"or i64 "+lo+", "+high);continue;
            }
            if(c.name=="@dx.op.splitDouble.f64"){
                std::uint32_t op=0;std::string bits;
                if(c.args.size()!=2||!value32(c.args[0],op)||op!=102||
                    !begins(c.args[1],"double ")||!constant(std::string_view(c.args[1]).substr(7),bits))return false;
                splitValues.insert(c.result);
                finish(c.result,"or i64 "+bits+", 0");continue;
            }
        }
        const auto equal=code.find(" = ");
        if(equal!=std::string_view::npos){
            const auto name=std::string(code.substr(0,equal));
            const auto op=trim(code.substr(equal+3));
            constexpr std::string_view rawExtract="extractvalue %dx.types.ResRet.f64 ";
            constexpr std::string_view rawInsert="insertvalue %dx.types.ResRet.f64 ";
            if(begins(op,rawExtract)){
                finish(name,"extractvalue %dx.types.ResRet.i64 "+std::string(op.substr(rawExtract.size())));continue;
            }
            if(begins(op,rawInsert)){
                Fields fields;
                if(!tuple("!{"+std::string(op.substr(rawInsert.size()))+"}",fields)||fields.size()<3)return false;
                if(begins(fields[1],"double ")){
                    std::string bits;
                    if(!constant(std::string_view(fields[1]).substr(7),bits))return false;
                    fields[1]="i64 "+bits;
                }else if(!begins(fields[1],"i32 "))return false;
                std::string operation="insertvalue %dx.types.ResRet.i64 "+fields[0];
                for(std::size_t n=1;n<fields.size();++n)operation+=", "+fields[n];
                finish(name,operation);continue;
            }
            constexpr std::string_view extract="extractvalue %dx.types.splitdouble ";
            if(begins(op,extract)){
                Fields fields;
                if(!tuple("!{"+std::string(op.substr(extract.size()))+"}",fields)||fields.size()<2||
                   !splitValues.count(fields[0]))return false;
                std::uint32_t index=0;
                if(!number(fields[1],index)||index>1)return false;
                const auto bits=index?emit("upper","lshr i64 "+fields[0]+", 32"):fields[0];
                finish(name,"trunc i64 "+bits+" to i32");continue;
            }
            constexpr std::string_view cbExtract="extractvalue %dx.types.CBufRet.f64 ";
            if(begins(op,cbExtract)){
                Fields fields;std::uint32_t index=0;
                if(!tuple("!{"+std::string(op.substr(cbExtract.size()))+"}",fields)||fields.size()<2||
                    !cbufferValues.count(fields[0])||!number(fields[1],index)||index>1)return false;
                const auto low=emit("low","extractvalue %dx.types.CBufRet.i32 "+fields[0]+", "+std::to_string(index*2));
                const auto high=emit("high","extractvalue %dx.types.CBufRet.i32 "+fields[0]+", "+std::to_string(index*2+1));
                const auto lo=emit("lo","zext i32 "+low+" to i64");
                const auto hi=emit("hi","zext i32 "+high+" to i64");
                const auto shifted=emit("shifted","shl i64 "+hi+", 32");
                finish(name,"or i64 "+lo+", "+shifted);continue;
            }
            if(begins(op,"fcmp ")){
                const auto type=op.find("double ");
                if(type!=std::string_view::npos){
                    const auto modifiers=trim(op.substr(5,type-5));
                    const auto space=modifiers.rfind(' ');
                    const auto predicate=space==std::string_view::npos?modifiers:modifiers.substr(space+1);
                    Fields fields;std::string a,b;
                    if(!tuple("!{"+std::string(op.substr(type+7))+"}",fields)||fields.size()<2||
                        !constant(fields[0],a)||!constant(fields[1],b))return false;
                    const auto comparison=emitDoubleComparison(emit,a,b);
                    const auto greater=emit("greater","xor i1 "+emit("le","or i1 "+comparison.less+", "+comparison.equal)+", true");
                    std::string condition;
                    if(predicate=="false"||predicate=="true")condition=std::string(predicate);
                    else if(predicate=="ord")condition=emit("ord","xor i1 "+comparison.unordered+", true");
                    else if(predicate=="uno")condition=comparison.unordered;
                    else if(predicate.size()==3&&(predicate.front()=='o'||predicate.front()=='u')){
                        const auto test=predicate.substr(1);
                        if(test=="eq")condition=comparison.equal;
                        else if(test=="ne")condition=emit("ne","xor i1 "+comparison.equal+", true");
                        else if(test=="lt")condition=comparison.less;
                        else if(test=="le")condition=emit("cmpLE","or i1 "+comparison.less+", "+comparison.equal);
                        else if(test=="gt")condition=greater;
                        else if(test=="ge")condition=emit("cmpGE","or i1 "+greater+", "+comparison.equal);
                        else return false;
                        if(predicate.front()=='u')condition=emit("unorderedResult","or i1 "+comparison.unordered+", "+condition);
                        else{
                            const auto ordered=emit("ordered","xor i1 "+comparison.unordered+", true");
                            condition=emit("orderedResult","and i1 "+ordered+", "+condition);
                        }
                    }else return false;
                    finish(name,"or i1 "+condition+", false");continue;
                }
            }
            if(begins(op,"phi double ")){
                Fields incoming;
                if(!tuple("!{"+std::string(op.substr(11))+"}",incoming)||incoming.empty())return false;
                std::string operation="phi i64 ";
                bool first=true;
                for(const auto &field:incoming){
                    if(!first)operation+=", ";
                    first=false;
                    if(begins(field,"!")){operation+=field;continue;}
                    const auto source=trim(field);
                    if(source.size()<2||source.front()!='['||source.back()!=']')return false;
                    Fields pair;std::string bits;
                    if(!tuple("!{"+std::string(source.substr(1,source.size()-2))+"}",pair)||pair.size()!=2||
                        !constant(pair[0],bits)||pair[1].empty()||pair[1].front()!='%')return false;
                    operation+="[ "+bits+", "+pair[1]+" ]";
                }
                finish(name,operation);continue;
            }
            if(begins(op,"select ")&&op.find("double ")!=std::string_view::npos){
                const auto cond=op.find("i1 ");Fields fields;std::string a,b;
                if(cond==std::string_view::npos||!tuple("!{"+std::string(op.substr(cond))+"}",fields)||fields.size()<3||
                    !begins(fields[1],"double ")||!begins(fields[2],"double ")||
                    !constant(std::string_view(fields[1]).substr(7),a)||!constant(std::string_view(fields[2]).substr(7),b))return false;
                finish(name,"select "+fields[0]+", i64 "+a+", i64 "+b);continue;
            }
            if(begins(op,"fptrunc double ")){
                const auto end=op.find(" to ");
                std::string bits;
                if(end==std::string_view::npos||!constant(op.substr(15,end-15),bits))return false;
                const auto type=trim(op.substr(end+4));
                const bool half=begins(type,"half");
                if(!half&&!begins(type,"float"))return false;
                const auto result=emitDoubleToFloat(emit,bits,half?16:32,!half&&flushFloat);
                finish(name,half?"bitcast i16 "+result+" to half":"bitcast i32 "+result+" to float");continue;
            }
            if(begins(op,"bitcast double ")){
                const auto end=op.find(" to i64");std::string bits;
                if(end==std::string_view::npos||!constant(op.substr(15,end-15),bits))return false;
                finish(name,"or i64 "+bits+", 0");continue;
            }
            if(begins(op,"bitcast i64 ")&&op.find(" to double")!=std::string_view::npos){
                const auto end=op.find(" to double");
                finish(name,"or i64 "+std::string(op.substr(12,end-12))+", 0");continue;
            }
            if(begins(op,"fpext ")&&op.find(" to double")!=std::string_view::npos){
                const auto end=op.find(" to double");
                const bool half=begins(op,"fpext half ");
                if(!half&&!begins(op,"fpext float "))return false;
                const auto begin=half?11u:12u;
                const auto result=emitFloatToDouble(emit,std::string(trim(op.substr(begin,end-begin))),half?16:32,!half&&flushFloat);
                finish(name,"or i64 "+result+", 0");continue;
            }
            if((begins(op,"sitofp ")||begins(op,"uitofp "))&&op.find(" to double")!=std::string_view::npos){
                const auto end=op.find(" to double");
                const auto typeEnd=op.find(' ',7);
                if(typeEnd==std::string_view::npos||typeEnd>=end||op[7]!='i')return false;
                std::uint32_t width=0;
                if(!number(op.substr(8,typeEnd-8),width)||(width!=16&&width!=32&&width!=64))return false;
                const auto result=emitIntegerToDouble(emit,std::string(trim(op.substr(typeEnd+1,end-typeEnd-1))),width,begins(op,"sitofp "));
                finish(name,"or i64 "+result+", 0");continue;
            }
            if(begins(op,"fptosi double ")||begins(op,"fptoui double ")){
                const auto end=op.find(" to i");std::string bits;
                if(end==std::string_view::npos||!constant(op.substr(14,end-14),bits))return false;
                auto type=op.substr(end+5);
                type=type.substr(0,type.find_first_of(", "));
                std::uint32_t width=0;
                if(!number(type,width)||(width!=16&&width!=32&&width!=64))return false;
                const auto result=emitDoubleToInteger(emit,bits,width,begins(op,"fptosi "));
                finish(name,width==64?"or i64 "+result+", 0":"trunc i64 "+result+" to i"+std::to_string(width));continue;
            }
            if(begins(op,"fadd ")||begins(op,"fsub ")||begins(op,"fmul ")||begins(op,"fdiv ")||begins(op,"frem ")){
                const auto type=op.find("double ");
                if(type!=std::string_view::npos){
                    Fields fields;std::string aBits,bBits;
                    if(!tuple("!{"+std::string(op.substr(type+7))+"}",fields)||fields.size()<2||
                        !constant(fields[0],aBits)||!constant(fields[1],bBits))return false;
                    const auto a=decodeIntegerFloat(emit,"a",aBits,64,52),b=decodeIntegerFloat(emit,"b",bBits,64,52);
                    const auto bits=begins(op,"fmul ")?emitWideFloatProduct(emit,a,b,nullptr):
                        begins(op,"fdiv ")?emitWideFloatDivision(emit,a,b):begins(op,"frem ")?emitDoubleRemainder(emit,a,b):
                        emitIntegerFloatAdd(emit,a,b,64,52,begins(op,"fsub "));
                    finish(name,"or i64 "+bits+", 0");continue;
                }
            }
        }
        if(code.find("double")!=std::string_view::npos){
            const auto assignment=code.find(" = ");
            const auto operation=assignment==std::string_view::npos?code:trim(code.substr(assignment+3));
            const bool allowed=begins(code,"define ")||begins(code,"!")||begins(code,"@")||
                (begins(code,"declare ")&&code.find("@dx.op.")==std::string_view::npos)||
                (begins(code,"%")&&begins(operation,"type "))||
                (operation.find("@dx.op.")==std::string_view::npos&&
                    (begins(operation,"call ")||begins(operation,"tail call ")||begins(operation,"ret ")||
                     begins(operation,"load ")||begins(operation,"store ")||begins(operation,"alloca ")||
                     begins(operation,"getelementptr ")||begins(operation,"bitcast ")||begins(operation,"addrspacecast ")||
                     begins(operation,"ptrtoint ")||begins(operation,"inttoptr ")||begins(operation,"icmp ")||
                     begins(operation,"phi ")||begins(operation,"select ")||begins(operation,"extractvalue ")||
                     begins(operation,"insertvalue ")));
            std::string projected;
            if(allowed&&projectTypes(code,projected)){
                line=std::move(projected);changed=true;continue;
            }
        }
        if(code.find("double ")!=std::string_view::npos||code.find(".f64")!=std::string_view::npos||
            code.find("%dx.types.splitdouble")!=std::string_view::npos)return false;
    }
    if(!changed)return false;
    if(original.find("!\"dxbc2dxil ")!=std::string_view::npos&&!normalizeLegacyModule(doc))return false;
    if(!projectDoubleTypeAnnotations(doc))return false;
    Fields entries;
    if(!doc.get("!dx.entryPoints",entries)||entries.empty())return false;
    constexpr std::uint64_t doubleFlags=(1ull<<2)|(1ull<<6),int64Ops=1ull<<20;
    for(const auto &reference:entries){
        Fields entry,props;
        if(!doc.get(reference,entry)||entry.size()!=5||
            (entry[4]!="null"&&!doc.get(entry[4],props))||props.size()%2)return false;
        bool found=false,modified=false;
        for(std::size_t n=0;n<props.size();n+=2){
            std::uint32_t tag=0;if(!value32(props[n],tag))return false;
            if(!tag){
                std::uint64_t flags=0;if(found||!value64(props[n+1],flags))return false;
                if(entries.size()==1||(flags&doubleFlags)){
                    props[n+1]="i64 "+std::to_string((flags&~doubleFlags)|int64Ops);modified=true;
                }
                found=true;
            }
        }
        if(!found&&entries.size()==1){
            props.emplace_back("i32 0");props.emplace_back("i64 "+std::to_string(int64Ops));modified=true;
        }
        if(modified){
            if(entry[4]=="null"){entry[4]=doc.add(props);doc.set(reference,entry);}
            else doc.set(entry[4],props);
        }
    }
    bool needWaveType=waveBallotType&&original.find("%dx.types.fouri32 = type")==std::string_view::npos;
    bool declared=false;
    for(const auto &line:doc.lines){
        if(needWaveType&&begins(rawCode(line),"define ")){
            variant+="%dx.types.fouri32 = type { i32, i32, i32, i32 }\n";needWaveType=false;
        }
        if(!declared&&begins(rawCode(line),"!")){
            for(const auto &declaration:newDeclarations)variant+=declaration.second+"\n";
            declared=true;
        }
        variant+=line;variant+='\n';
    }
    if(!declared)for(const auto &declaration:newDeclarations)variant+=declaration.second+"\n";
    return true;
}

bool legalizeLegacyRovLoopModule(std::string_view original,std::string &variant)
{
    variant.clear();
    if(original.find("!\"dxbc2dxil ")==std::string_view::npos||
        original.find("@dx.op.coverage.i32")==std::string_view::npos||
        original.find(" = phi ")==std::string_view::npos)return false;
    ModuleText doc(original);
    Fields names,resources,uavs;
    if(!doc.get("!dx.resources",names)||names.size()!=1||
        !doc.get(names[0],resources)||resources.size()!=4||
        resources[1]=="null"||!doc.get(resources[1],uavs))return false;
    bool ordered=false;
    for(const auto &item:uavs){
        Fields row;
        if(!doc.get(item,row)||row.size()!=11)return false;
        ordered|=row[9]=="i1 true";
    }
    if(!ordered||!normalizeLegacyModule(doc))return false;
    for(const auto &line:doc.lines){variant+=line;variant+='\n';}
    return true;
}

bool legalizePreservedDivisionMadModule(std::string_view original,std::string &variant)
{
    variant.clear();
    if(original.find(preserveFloatDenorms)==std::string_view::npos||
        (original.find("fdiv ")==std::string_view::npos&&original.find("@dx.op.tertiary.f32")==std::string_view::npos))return false;
    ModuleText doc(original);
    const auto attributes=preservedFloatAttributes(doc);
    std::string prefix="asb.fp32.divmad.";
    while(original.find(prefix)!=std::string_view::npos)prefix+="x";
    bool preserved=false;
    std::uint32_t serial=0;
    for(auto &line:doc.lines){
        const auto code=rawCode(line);
        if(begins(code,"define ")){preserved=preservedFloatFunction(code,attributes);continue;}
        if(code=="}"){preserved=false;continue;}
        if(!preserved)continue;
        RawCall call;std::uint32_t op=0;
        const bool mad=rawCall(line,call)&&call.name=="@dx.op.tertiary.f32"&&
            !call.args.empty()&&value32(call.args[0],op)&&op==46;
        Fields args;
        std::string result,metadata;
        if(mad){
            if(call.type!="float"||call.args.size()!=4||call.result.empty())return false;
            for(unsigned i=1;i<4;++i){
                if(!begins(call.args[i],"float "))return false;
                args.push_back(call.args[i].substr(6));
            }
            result=call.result;
            if(const auto at=call.suffix.find(", !");at!=std::string::npos)metadata=call.suffix.substr(at);
        }else{
            const auto equal=code.find(" = fdiv ");
            if(equal==std::string_view::npos)continue;
            const auto operands=code.substr(equal+8);
            const auto type=operands.find("float ");
            if(type==std::string_view::npos||operands.substr(0,type).find('<')!=std::string_view::npos)continue;
            if(!tuple("!{"+std::string(operands.substr(type+6))+"}",args)||args.size()<2)return false;
            for(std::size_t i=2;i<args.size();++i){if(!begins(args[i],"!"))return false;metadata+=", "+args[i];}
            result=std::string(trim(code.substr(0,equal)));
        }
        if(result.empty()||result.front()!='%')return false;
        const auto stem="%"+prefix+std::to_string(serial++)+".";
        std::string replacement;
        const auto emit=[&](const std::string &name,const std::string &expression){
            const auto value=stem+name;
            replacement+="  "+value+" = "+expression+"\n";
            return value;
        };
        const auto operand=[&](const std::string &name,const std::string &value){
            const auto wide=emitFloatToDouble(integerEmitter(emit,name+".promote."),value,32,false);
            return decodeIntegerFloat(emit,name,wide,64,52);
        };
        const auto a=operand("a",args[0]),b=operand("b",args[1]);
        std::string bits;
        if(mad){
            const auto c=operand("c",args[2]);
            bits=emitWideFloatProduct(emit,a,b,&c,32);
        }else bits=emitWideFloatDivision(emit,a,b,32);
        replacement+="  "+result+" = bitcast i32 "+bits+" to float"+metadata;
        line=std::move(replacement);
    }
    if(!serial||!markPreservedArithmeticInt64(doc)||!removeUnusedDxilDeclarations(doc))return false;
    for(const auto &line:doc.lines)variant+=line+"\n";
    return true;
}

bool legalizeTranscendentalSpecialValuesModule(std::string_view original,std::string &variant,bool &normalRequired)
{
    variant.clear();normalRequired=false;
    const bool classification=original.find("@dx.op.isSpecialFloat.")!=std::string_view::npos;
    if(original.find("@dx.op.unary.f32")==std::string_view::npos&&
        original.find("@dx.op.unary.f16")==std::string_view::npos&&!classification)return false;
    ModuleText doc(original);
    std::string prefix="asb.transcendental.";
    while(original.find(prefix)!=std::string_view::npos)prefix+="x";
    std::uint32_t serial=0;
    if(classification)for(const auto &line:doc.lines){
        RawCall call;std::uint32_t op=0;
        if(rawCall(line,call)&&begins(call.name,"@dx.op.isSpecialFloat.")&&!call.args.empty()&&
            value32(call.args[0],op)&&op==11)normalRequired=true;
    }
    for(auto &line:doc.lines){
        RawCall call;std::uint32_t op=0;
        if(!rawCall(line,call)||call.result.empty()||call.args.size()!=2||!value32(call.args[0],op))continue;
        if(op==11&&begins(call.name,"@dx.op.isSpecialFloat.")){
            if(call.type!="i1")return false;
            const bool half=call.name=="@dx.op.isSpecialFloat.f16";
            const bool fp32=call.name=="@dx.op.isSpecialFloat.f32";
            if(!half&&!fp32)return false;
            const std::string type=half?"half ":"float ",integer=half?"i16":"i32";
            if(!begins(call.args[1],type))return false;
            const auto mask=std::to_string(half?31744u:2139095040u);
            const auto stem="%"+prefix+std::to_string(serial++)+".";
            std::string replacement="  "+stem+"bits = bitcast "+call.args[1]+" to "+integer+"\n";
            replacement+="  "+stem+"exponent = and "+integer+" "+stem+"bits, "+mask+"\n";
            replacement+="  "+stem+"nonzero = icmp ne "+integer+" "+stem+"exponent, 0\n";
            replacement+="  "+stem+"finite = icmp ne "+integer+" "+stem+"exponent, "+mask+"\n";
            replacement+="  "+call.result+" = and i1 "+stem+"nonzero, "+stem+"finite";
            if(const auto at=call.suffix.find(", !");at!=std::string::npos)replacement+=call.suffix.substr(at);
            line=std::move(replacement);
            continue;
        }
        const bool half=call.name=="@dx.op.unary.f16"&&call.type=="half";
        const bool fp32=call.name=="@dx.op.unary.f32"&&call.type=="float";
        const bool ht=op==20;
        if((!half&&!fp32)||(!ht&&!(fp32&&(op==12||op==13))))continue;
        const auto type=call.type+" ";
        if(!begins(call.args[1],type))return false;
        const auto argument=call.args[1].substr(type.size());
        const auto integer=std::string(half?"i16":"i32");
        const auto magnitudeMask=std::to_string(half?32767u:2147483647u);
        const auto signMask=std::to_string(half?32768u:2147483648u);
        const auto infinity=std::to_string(half?31744u:2139095040u);
        const auto one=std::to_string(half?15360u:1065353216u);
        const auto nan=std::to_string(half?32256u:2143289344u);
        const auto stem="%"+prefix+std::to_string(serial++)+".";
        std::string replacement=rawRender(call,call.args,stem+"native",true);
        const auto emit=[&](const std::string &name,const std::string &operation){
            const auto value=stem+name;
            replacement+="  "+value+" = "+operation+"\n";
            return value;
        };
        const auto bits=emit("input","bitcast "+type+argument+" to "+integer);
        const auto magnitude=emit("magnitude","and "+integer+" "+bits+", "+magnitudeMask);
        const auto native=emit("nativeBits","bitcast "+type+stem+"native to "+integer);
        std::string result;
        if(ht){
            const auto inf=emit("infinite","icmp eq "+integer+" "+magnitude+", "+infinity);
            const auto sign=emit("sign","and "+integer+" "+bits+", "+signMask);
            const auto limit=emit("limit","or "+integer+" "+sign+", "+one);
            const auto limited=emit("limited","select i1 "+inf+", "+integer+" "+limit+", "+integer+" "+native);
            const auto zero=emit("zero","icmp eq "+integer+" "+magnitude+", 0");
            const auto finite=emit("finite","select i1 "+zero+", "+integer+" "+bits+", "+integer+" "+limited);
            const auto invalid=emit("nan","icmp ugt "+integer+" "+magnitude+", "+infinity);
            result=emit("result","select i1 "+invalid+", "+integer+" "+nan+", "+integer+" "+finite);
        }else{
            const auto invalid=emit("nonfinite","icmp uge "+integer+" "+magnitude+", "+infinity);
            result=emit("result","select i1 "+invalid+", "+integer+" "+nan+", "+integer+" "+native);
        }
        replacement+="  "+call.result+" = bitcast "+integer+" "+result+" to "+call.type;
        line=std::move(replacement);
    }
    if(!serial||(normalRequired&&!removeUnusedDxilDeclarations(doc)))return false;
    for(const auto &line:doc.lines)variant+=line+"\n";
    return true;
}

bool legalizeIntegerIntrinsicsModule(std::string_view original,std::string &variant)
{
    variant.clear();
    if(original.find("@dx.op.binaryWithCarryOrBorrow.i32")==std::string_view::npos&&
        original.find("@dx.op.unaryBits.i16")==std::string_view::npos&&
        original.find("@dx.op.waveActiveOp.i64")==std::string_view::npos)return false;
    ModuleText doc(original);
    std::string prefix="asb.integer.intrinsic.";
    while(original.find(prefix)!=std::string_view::npos)prefix+="x";
    std::uint32_t serial=0;
    bool needsUnary=false,needsWave=false;
    for(std::size_t begin=0;begin<doc.lines.size();++begin){
        if(!begins(rawCode(doc.lines[begin]),"define "))continue;
        std::size_t end=begin+1;
        while(end<doc.lines.size()&&rawCode(doc.lines[end])!="}")++end;
        if(end==doc.lines.size())return false;
        std::map<std::size_t,std::string> edits;
        for(std::size_t i=begin+1;i<end;++i){
            RawCall call;std::uint32_t op=0;
            if(!rawCall(doc.lines[i],call)||call.result.empty()||call.args.empty()||!value32(call.args[0],op))continue;
            const auto stem="%"+prefix+std::to_string(serial)+".";
            if(call.name=="@dx.op.binaryWithCarryOrBorrow.i32"&&op==44){
                if(call.type!="%dx.types.i32c"||call.args.size()!=3||!begins(call.args[1],"i32 ")||
                    !begins(call.args[2],"i32 "))return false;
                const auto a=call.args[1].substr(4),b=call.args[2].substr(4);
                const auto carry=stem+"carry";
                auto replacement="  "+call.result+" = add i32 "+a+", "+b;
                if(const auto metadata=call.suffix.find(", !");metadata!=std::string::npos)replacement+=call.suffix.substr(metadata);
                replacement+="\n  "+carry+" = icmp ult i32 "+call.result+", "+a;
                edits[i]=std::move(replacement);
                for(std::size_t j=begin+1;j<end;++j){
                    if(j==i)continue;
                    bool used=false;rawReferences(doc.lines[j],[&](std::string_view reference){used|=reference==call.result;});
                    if(!used)continue;
                    std::string output;unsigned lane=0;
                    if(!rawExtract(doc.lines[j],call,output,lane)||lane>1)return false;
                    auto scalar="  "+output+(lane?" = or i1 "+carry+", false":" = add i32 "+call.result+", 0");
                    const auto code=rawCode(doc.lines[j]);
                    if(const auto metadata=code.find(", !");metadata!=std::string_view::npos)scalar+=code.substr(metadata);
                    edits[j]=std::move(scalar);
                }
                ++serial;
            }else if(call.name=="@dx.op.unaryBits.i16"&&(op==33||op==34)){
                if(call.type!="i32"||call.args.size()!=2||!begins(call.args[1],"i16 "))return false;
                auto value=call.args[1].substr(4);
                std::string replacement;
                if(op==34){
                    const auto negative=stem+"negative",inverted=stem+"inverted",normalized=stem+"normalized";
                    replacement+="  "+negative+" = icmp slt i16 "+value+", 0\n";
                    replacement+="  "+inverted+" = xor i16 "+value+", -1\n";
                    replacement+="  "+normalized+" = select i1 "+negative+", i16 "+inverted+", i16 "+value+"\n";
                    value=normalized;
                }
                const auto extended=stem+"extended",shifted=stem+"shifted";
                replacement+="  "+extended+" = zext i16 "+value+" to i32\n";
                replacement+="  "+shifted+" = shl i32 "+extended+", 16\n";
                call.name="@dx.op.unaryBits.i32";
                replacement+=rawRender(call,{"i32 33","i32 "+shifted},call.result,true);
                edits[i]=std::move(replacement);needsUnary=true;++serial;
            }else if(call.name=="@dx.op.waveActiveOp.i64"&&op==119&&call.args.size()==4&&call.args[2]=="i8 2"){
                if(call.type!="i64"||!begins(call.args[1],"i64 ")||
                    (call.args[3]!="i8 0"&&call.args[3]!="i8 1"))return false;
                const auto value=call.args[1].substr(4);
                std::string replacement;
                const auto emit=[&](std::string_view name,std::string expression){
                    const auto result=stem+std::string(name);
                    replacement+="  "+result+" = "+expression+"\n";
                    return result;
                };
                const auto upper=emit("upper","lshr i64 "+value+", 32");
                const auto high=emit("high","trunc i64 "+upper+" to i32");
                const auto low=emit("low","trunc i64 "+value+" to i32");
                const auto minHigh=emit("min.high","call i32 @dx.op.waveActiveOp.i32(i32 119, i32 "+high+", i8 2, "+call.args[3]+")");
                const auto matches=emit("matches","icmp eq i32 "+high+", "+minHigh);
                const auto candidate=emit("candidate","select i1 "+matches+", i32 "+low+", i32 -1");
                const auto minLow=emit("min.low","call i32 @dx.op.waveActiveOp.i32(i32 119, i32 "+candidate+", i8 2, i8 1)");
                const auto wideHigh=emit("wide.high","zext i32 "+minHigh+" to i64");
                const auto shifted=emit("shifted","shl i64 "+wideHigh+", 32");
                const auto wideLow=emit("wide.low","zext i32 "+minLow+" to i64");
                replacement+="  "+call.result+" = or i64 "+shifted+", "+wideLow;
                if(const auto metadata=call.suffix.find(", !");metadata!=std::string::npos)replacement+=call.suffix.substr(metadata);
                edits[i]=std::move(replacement);needsWave=true;++serial;
            }
        }
        for(auto &[site,replacement]:edits)doc.lines[site]=std::move(replacement);
        begin=end;
    }
    if(!serial||!removeUnusedDxilDeclarations(doc))return false;
    bool declaredUnary=!needsUnary||original.find("declare i32 @dx.op.unaryBits.i32")!=std::string_view::npos;
    bool declaredWave=!needsWave||original.find("declare i32 @dx.op.waveActiveOp.i32")!=std::string_view::npos;
    for(const auto &line:doc.lines){
        const auto code=rawCode(line);
        if(begins(code,"attributes ")||begins(code,"!")){
            if(!declaredUnary){
                variant+="declare i32 @dx.op.unaryBits.i32(i32, i32) nounwind readnone\n";
                declaredUnary=true;
            }
            if(!declaredWave){
                variant+="declare i32 @dx.op.waveActiveOp.i32(i32, i32, i8, i8) nounwind\n";
                declaredWave=true;
            }
        }
        variant+=line+"\n";
    }
    return declaredUnary&&declaredWave;
}

bool legalizeTextureOffsetsModule(std::string_view original,std::string &variant)
{
    variant.clear();
    if(original.find("@dx.op.sample")==std::string_view::npos&&original.find("@dx.op.textureLoad.")==std::string_view::npos)return false;
    ModuleText doc(original);
    Fields models,model;std::uint32_t major=0,minor=0;
    if(!doc.get("!dx.shaderModel",models)||models.size()!=1||!doc.get(models[0],model)||model.size()!=3||
        !value32(model[1],major)||major!=6||!value32(model[2],minor)||minor<7)return false;
    std::string prefix="asb.texture.offset.";
    while(original.find(prefix)!=std::string_view::npos)prefix+="x";
    std::size_t serial=0;
    for(auto &line:doc.lines){
        RawCall call;std::uint32_t opcode=0;
        if(!rawCall(line,call)||call.result.empty()||call.args.empty()||!value32(call.args[0],opcode))continue;
        const bool load=opcode==66&&begins(call.name,"@dx.op.textureLoad.")&&call.args.size()==9;
        const bool sample=((opcode>=60&&opcode<=65)||opcode==224||opcode==254||opcode==255)&&
            begins(call.name,"@dx.op.sample")&&call.args.size()>=11;
        if(!load&&!sample)continue;
        const unsigned first=load?6:7;
        auto args=call.args;
        std::string replacement;
        bool changed=false;
        for(unsigned i=first;i<first+3;++i){
            std::uint32_t value=0;
            if(args[i]=="i32 undef")continue;
            if(value32(args[i],value)){
                const auto normalized=static_cast<std::int32_t>(value&7u)-static_cast<std::int32_t>(value&8u);
                if(value!=static_cast<std::uint32_t>(normalized)){
                    args[i]="i32 "+std::to_string(normalized);changed=true;
                }
                continue;
            }
            if(!begins(args[i],"i32 %"))return false;
            const auto stem="%"+prefix+std::to_string(serial)+"."+std::to_string(i-first);
            replacement+="  "+stem+".shift = shl "+args[i]+", 28\n";
            replacement+="  "+stem+" = ashr i32 "+stem+".shift, 28\n";
            args[i]="i32 "+stem;changed=true;
        }
        if(changed){line=replacement+rawRender(call,args,call.result,true);++serial;}
    }
    if(!serial)return false;
    for(const auto &line:doc.lines)variant+=line+"\n";
    return true;
}

bool legalizeIntegerDivisionModule(std::string_view original,std::string &variant)
{
    variant.clear();
    if(original.find("!\"dxbc2dxil ")!=std::string_view::npos)return false;
    if(original.find("udiv ")==std::string_view::npos&&original.find("urem ")==std::string_view::npos&&
        original.find("sdiv ")==std::string_view::npos&&original.find("srem ")==std::string_view::npos)return false;
    ModuleText doc(original);
    std::string prefix="asb.idiv.";
    while(original.find(prefix)!=std::string_view::npos)prefix+="x";
    bool changed=false;
    std::size_t serial=0;
    for(auto &line:doc.lines){
        const auto code=rawCode(line);
        const auto eq=code.find(" = ");
        if(eq==std::string_view::npos||!begins(code,"%"))continue;
        const auto result=std::string(code.substr(0,eq));
        auto rest=code.substr(eq+3);
        const auto split=rest.find(' ');
        if(split==std::string_view::npos)continue;
        const auto op=std::string(rest.substr(0,split));
        if(op!="udiv"&&op!="urem"&&op!="sdiv"&&op!="srem")continue;
        rest=trim(rest.substr(split+1));
        const bool exact=begins(rest,"exact ");
        if(exact)rest=trim(rest.substr(6));
        if(!begins(rest,"i32 "))continue;
        Fields args;
        if(!tuple("!{"+std::string(rest.substr(4))+"}",args)||args.size()<2||
            !begins(args[1],"%"))continue;
        bool attachments=true;
        for(std::size_t i=2;i<args.size();++i)attachments&=begins(args[i],"!");
        if(!attachments)continue;
        const auto tag="%"+prefix+std::to_string(serial++);
        const auto zero=tag+".zero",safe=tag+".safe",value=tag+".value";
        std::string replacement="  "+zero+" = icmp eq i32 "+args[1]+", 0\n";
        replacement+="  "+safe+" = select i1 "+zero+", i32 1, i32 "+args[1]+"\n";
        replacement+="  "+value+" = "+op+(exact?" exact":"")+" i32 "+args[0]+", "+safe+"\n";
        replacement+="  "+result+" = select i1 "+zero+", i32 -1, i32 "+value;
        for(std::size_t i=2;i<args.size();++i)replacement+=", "+args[i];
        line=std::move(replacement);changed=true;
    }
    if(!changed)return false;
    for(const auto &line:doc.lines)variant+=line+"\n";
    return true;
}

bool legalizeEmptyWaveReadFirstModule(std::string_view original,std::string &variant)
{
    variant.clear();
    if(original.find("@dx.op.waveReadLaneFirst.")==std::string_view::npos||
        original.find("waveops-include-helper-lanes")!=std::string_view::npos)return false;
    ModuleText doc(original);Fields models,model;
    if(!doc.get("!dx.shaderModel",models)||models.size()!=1||!doc.get(models[0],model)||model.size()!=3||model[0]!="!\"ps\"")return false;
    std::string prefix="asb.emptysimd.";while(original.find(prefix)!=std::string_view::npos)prefix+="x";
    std::uint32_t serial=0;
    for(auto &line:doc.lines){
        RawCall call;std::uint32_t opcode=0;
        if(!rawCall(line,call)||!begins(call.name,"@dx.op.waveReadLaneFirst."))continue;
        if(call.result.empty()||call.args.size()!=2||!value32(call.args[0],opcode)||opcode!=118||
            (call.type!="i1"&&call.type!="i16"&&call.type!="i32"&&call.type!="i64"&&
             call.type!="half"&&call.type!="float"&&call.type!="double"))return false;
        const auto tag="%"+prefix+std::to_string(serial++);
        const auto ballot=tag+".ballot",native=tag+".native",active=tag+".active";
        std::string insertion="  "+ballot+" = call %dx.types.fouri32 @dx.op.waveActiveBallot(i32 116, i1 true)\n";
        for(unsigned i=0;i<4;++i)insertion+="  "+tag+".word"+std::to_string(i)+" = extractvalue %dx.types.fouri32 "+ballot+", "+std::to_string(i)+"\n";
        insertion+="  "+tag+".lo = or i32 "+tag+".word0, "+tag+".word1\n";
        insertion+="  "+tag+".hi = or i32 "+tag+".word2, "+tag+".word3\n";
        insertion+="  "+tag+".mask = or i32 "+tag+".lo, "+tag+".hi\n";
        insertion+="  "+active+" = icmp ne i32 "+tag+".mask, 0\n";
        insertion+=rawRender(call,call.args,native,true);
        insertion+="  "+call.result+" = select i1 "+active+", "+call.type+" "+native+", "+call.type+" zeroinitializer";
        line=std::move(insertion);
    }
    if(!serial)return false;
    const bool typeMissing=original.find("%dx.types.fouri32 = type")==std::string_view::npos;
    const bool declarationMissing=original.find("declare %dx.types.fouri32 @dx.op.waveActiveBallot")==std::string_view::npos;
    bool typeAdded=!typeMissing,declarationAdded=!declarationMissing;
    for(const auto &line:doc.lines){
        const auto code=rawCode(line);
        if(!typeAdded&&(begins(code,"define ")||begins(code,"declare "))){variant+="%dx.types.fouri32 = type { i32, i32, i32, i32 }\n";typeAdded=true;}
        if(!declarationAdded&&(begins(code,"attributes ")||begins(code,"!"))){
            variant+="declare %dx.types.fouri32 @dx.op.waveActiveBallot(i32, i1) nounwind readnone\n";declarationAdded=true;
        }
        variant+=line+"\n";
    }
    return typeAdded&&declarationAdded;
}

bool legalizeDiscardedUavModule(std::string_view original,std::string &variant,bool &required)
{
    variant.clear();required=false;
    if(original.find("@dx.op.discard(")==std::string_view::npos)return false;
    ModuleText doc(original);Fields models,model,entries,entry,signatures,inputs;
    if(!doc.get("!dx.shaderModel",models)||models.size()!=1||!doc.get(models[0],model)||model.size()!=3||model[0]!="!\"ps\""||
       !doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entries[0],entry)||entry.size()!=5||
       !doc.get(entry[2],signatures)||signatures.size()!=3||!doc.get(signatures[0],inputs))return false;
    bool sampleFrequency=false;
    for(const auto &ref:inputs){
        Fields element;std::uint32_t kind=0,interpolation=0;
        if(!doc.get(ref,element)||element.size()!=11||!value8(element[3],kind)||!value8(element[5],interpolation))return false;
        sampleFrequency|=kind==12||interpolation==6||interpolation==7;
    }
    if(!sampleFrequency)return false;
    const auto mutation=[](std::uint32_t opcode){
        return opcode==67||opcode==69||opcode==70||opcode==78||opcode==79||opcode==140||
            (opcode>=174&&opcode<=177)||opcode==225||opcode==304;
    };
    const auto at=entry[0].find('@');if(at==std::string::npos)return false;
    const auto symbol=entry[0].substr(at);
    std::size_t first=doc.lines.size(),end=doc.lines.size(),declarations=doc.lines.size(),functions=0;
    bool writes=false;
    for(std::size_t i=0;i<doc.lines.size();++i){
        const auto line=rawCode(doc.lines[i]);
        if(begins(line,"define ")){
            ++functions;
            if(line.find(symbol+"(")!=std::string_view::npos&&!line.empty()&&line.back()=='{')first=i+1;
        }
        if(first<i&&end==doc.lines.size()&&line=="}")end=i;
        if(declarations==doc.lines.size()&&(begins(line,"attributes ")||begins(line,"!")))declarations=i;
        RawCall call;std::uint32_t opcode=0;
        if(rawCall(line,call)&&!call.args.empty()&&value32(call.args[0],opcode)&&mutation(opcode))writes=true;
    }
    if(!writes)return false;
    required=true;
    if(functions!=1||first>=end||end>=declarations)return false;
    while(first<end){
        const auto line=rawCode(doc.lines[first]);
        if(line.empty()||line.back()==':'||line.find(" = alloca ")!=std::string_view::npos)++first;
        else break;
    }
    if(first>=end)return false;
    std::string prefix="asb.discard.";while(original.find(prefix)!=std::string_view::npos)prefix+="x";
    const auto state="%"+prefix+"state";
    std::map<std::size_t,std::string> edits;
    std::string definitions;
    unsigned serial=0;
    for(std::size_t i=first;i<end;++i){
        RawCall call;std::uint32_t opcode=0;
        if(!rawCall(doc.lines[i],call)||call.args.empty()||!value32(call.args[0],opcode))continue;
        const auto tag="%"+prefix+std::to_string(serial);
        if(opcode==82&&call.name=="@dx.op.discard"){
            if(call.args.size()!=2||!begins(call.args[1],"i1 ")||call.type!="void")return false;
            edits[i]="  "+tag+".old = load i1, i1* "+state+"\n  "+tag+".next = or i1 "+tag+".old, "+
                call.args[1].substr(3)+"\n  store i1 "+tag+".next, i1* "+state+"\n"+doc.lines[i]+"\n";
            ++serial;continue;
        }
        if(!mutation(opcode))continue;
        const auto helper="@"+prefix+std::to_string(serial++);
        std::string parameters="i1 %active",arguments="i1 "+tag+".active";
        auto operands=call.args;
        for(std::size_t n=1;n<operands.size();++n){
            const auto split=operands[n].rfind(' ');
            if(split==std::string::npos||split+1>=operands[n].size())return false;
            if(operands[n][split+1]!='%')continue;
            const auto parameter="%arg"+std::to_string(n);
            parameters+=", "+operands[n].substr(0,split)+" "+parameter;
            arguments+=", "+operands[n];
            operands[n]=operands[n].substr(0,split+1)+parameter;
        }
        const bool returns=call.type!="void";
        if(returns==call.result.empty())return false;
        definitions+="define internal "+call.type+" "+helper+"("+parameters+") alwaysinline {\nentry:\n"
            "  br i1 %active, label %write, label %skip\nwrite:\n"+
            rawRender(call,operands,returns?"%value":"",true)+
            (returns?"  ret "+call.type+" %value\n":"  ret void\n")+
            "skip:\n"+(returns?"  ret "+call.type+" undef\n":"  ret void\n")+"}\n";
        edits[i]="  "+tag+".discarded = load i1, i1* "+state+"\n  "+tag+".active = xor i1 "+tag+".discarded, true\n  "+
            (returns?call.result+" = ":"")+"call "+call.type+" "+helper+"("+arguments+")\n";
    }
    if(definitions.empty())return false;
    for(std::size_t i=0;i<doc.lines.size();++i){
        if(i==first)variant+="  "+state+" = alloca i1\n  store i1 false, i1* "+state+"\n";
        if(i==declarations)variant+=definitions;
        const auto edit=edits.find(i);
        if(edit!=edits.end())variant+=edit->second;else variant+=doc.lines[i]+"\n";
    }
    return true;
}

bool legalizeSampleHelperModule(std::string_view original,std::string &variant)
{
    variant.clear();
    if(original.find("@dx.op.isHelperLane.i1")==std::string_view::npos)return false;
    ModuleText doc(original);Fields models,model,entries,entry,signatures,inputs;
    if(!doc.get("!dx.shaderModel",models)||models.size()!=1||!doc.get(models[0],model)||model.size()!=3||model[0]!="!\"ps\""||
        !doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entries[0],entry)||entry.size()!=5||
        !doc.get(entry[2],signatures)||signatures.size()!=3||!doc.get(signatures[0],inputs))return false;
    bool sampleFrequency=false,sampleIndex=false;
    std::uint32_t nextId=0;
    for(const auto &ref:inputs){
        Fields element;std::uint32_t id=0,kind=0,interpolation=0;
        if(!doc.get(ref,element)||element.size()!=11||!value32(element[0],id)||id==UINT32_MAX||
            !value8(element[3],kind)||!value8(element[5],interpolation))return false;
        nextId=std::max(nextId,id+1);
        sampleIndex|=kind==12;
        sampleFrequency|=kind==12||interpolation==6||interpolation==7;
    }
    if(!sampleFrequency||nextId==UINT32_MAX)return false;
    std::string prefix="asb.samplehelper.";while(original.find(prefix)!=std::string_view::npos)prefix+="x";
    struct HelperProjection { std::string cast,type; };
    std::map<std::string,HelperProjection,std::less<>> helpers;
    std::uint32_t serial=0;
    bool readUsed=false,opUsed=false;
    for(auto &line:doc.lines){
        RawCall call;std::uint32_t opcode=0;
        if(!rawCall(line,call)){
            const auto code=rawCode(line);const auto eq=code.find(" = ");
            if(begins(code,"define ")||code=="}"){helpers.clear();continue;}
            if(eq==std::string_view::npos)continue;
            const auto result=trim(code.substr(0,eq)),expression=trim(code.substr(eq+3));
            for(const std::string_view cast:{"uitofp","sitofp","zext","sext"}){
                const auto start=std::string(cast)+" i1 ";
                if(!begins(expression,start))continue;
                const auto to=expression.find(" to ",start.size());if(to==std::string_view::npos)break;
                const auto source=trim(expression.substr(start.size(),to-start.size()));
                const auto helper=helpers.find(source);
                if(helper!=helpers.end()&&helper->second.type=="i1")
                    helpers.emplace(std::string(result),HelperProjection{std::string(cast),std::string(trim(expression.substr(to+4)))});
                break;
            }
            continue;
        }
        if(call.name=="@dx.op.isHelperLane.i1"){
            if(call.result.empty()||call.type!="i1"||call.args.size()!=1||!value32(call.args[0],opcode)||opcode!=221)return false;
            helpers.emplace(call.result,HelperProjection{"","i1"});continue;
        }
        const bool read=begins(call.name,"@dx.op.quadReadLaneAt."),op=begins(call.name,"@dx.op.quadOp.");
        if((!read&&!op)||call.args.size()!=3||!value32(call.args[0],opcode)||opcode!=(read?122u:123u)||call.result.empty())continue;
        const auto argumentType=call.type+" ";
        if(!begins(call.args[1],argumentType))continue;
        const auto helper=helpers.find(trim(std::string_view(call.args[1]).substr(argumentType.size())));
        if(helper==helpers.end()||helper->second.type!=call.type)continue;
        readUsed|=read;opUsed|=op;
        const auto tag="%"+prefix+std::to_string(serial++);
        const auto native=tag+".native",coverage=tag+".coverage",quadCoverage=tag+".quadcoverage",sample=tag+".sample",shift=tag+".shift";
        std::string insertion=rawRender(call,call.args,native,true);
        insertion+="  "+coverage+" = call i32 @dx.op.coverage.i32(i32 91)\n";
        insertion+="  "+quadCoverage+" = call i32 "+(read?"@dx.op.quadReadLaneAt.i32":"@dx.op.quadOp.i32")+
            "("+call.args[0]+", i32 "+coverage+", "+call.args[2]+")\n";
        insertion+="  "+sample+" = call i32 @dx.op.sampleIndex.i32(i32 90)\n";
        insertion+="  "+shift+" = and i32 "+sample+", 31\n";
        insertion+="  "+tag+".bits = lshr i32 "+quadCoverage+", "+shift+"\n";
        insertion+="  "+tag+".bit = and i32 "+tag+".bits, 1\n";
        insertion+="  "+tag+".uncovered = icmp eq i32 "+tag+".bit, 0\n";
        if(helper->second.cast.empty())insertion+="  "+call.result+" = or i1 "+native+", "+tag+".uncovered";
        else{
            insertion+="  "+tag+".value = "+helper->second.cast+" i1 "+tag+".uncovered to "+call.type+"\n";
            insertion+="  "+call.result+" = select i1 "+tag+".uncovered, "+call.type+" "+tag+".value, "+call.type+" "+native;
        }
        line=std::move(insertion);
    }
    if(!serial)return false;
    if(!sampleIndex){
        const auto indices=doc.add({"i32 0"});
        inputs.push_back(doc.add({"i32 "+std::to_string(nextId),"!\"SV_SampleIndex\"","i8 5","i8 12",indices,
            "i8 1","i32 1","i8 1","i32 -1","i8 -1","null"}));
        doc.set(signatures[0],inputs);
    }
    bool coverageDeclared=original.find("declare i32 @dx.op.coverage.i32(")!=std::string_view::npos;
    bool sampleDeclared=original.find("declare i32 @dx.op.sampleIndex.i32(")!=std::string_view::npos;
    bool readDeclared=!readUsed||original.find("declare i32 @dx.op.quadReadLaneAt.i32(")!=std::string_view::npos;
    bool opDeclared=!opUsed||original.find("declare i32 @dx.op.quadOp.i32(")!=std::string_view::npos;
    for(const auto &line:doc.lines){
        const auto code=rawCode(line);
        if(begins(code,"attributes ")||begins(code,"!")){
            if(!coverageDeclared){variant+="declare i32 @dx.op.coverage.i32(i32) nounwind readnone\n";coverageDeclared=true;}
            if(!sampleDeclared){variant+="declare i32 @dx.op.sampleIndex.i32(i32) nounwind readnone\n";sampleDeclared=true;}
            if(!readDeclared){variant+="declare i32 @dx.op.quadReadLaneAt.i32(i32, i32, i32) nounwind readnone\n";readDeclared=true;}
            if(!opDeclared){variant+="declare i32 @dx.op.quadOp.i32(i32, i32, i8) nounwind readnone\n";opDeclared=true;}
        }
        variant+=line+"\n";
    }
    return coverageDeclared&&sampleDeclared&&readDeclared&&opDeclared;
}

bool guardBandPositionModule(std::string_view original,std::string &variant)
{
    variant.clear();ModuleText doc(original);Fields models,model,entries,entry,signatures,outputs;
    if(!doc.get("!dx.shaderModel",models)||models.size()!=1||!doc.get(models[0],model)||model.size()!=3||model[0]!="!\"vs\""||
        !doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entries[0],entry)||entry.size()!=5||
        !doc.get(entry[2],signatures)||signatures.size()!=3||!doc.get(signatures[1],outputs))return false;
    std::uint32_t position=UINT32_MAX;
    for(const auto &ref:outputs){
        Fields element;std::uint32_t id=0,kind=0,rows=0,cols=0;
        if(!doc.get(ref,element)||element.size()!=11||!value32(element[0],id)||!value8(element[3],kind))return false;
        if(kind!=3)continue;
        if(position!=UINT32_MAX||!value32(element[6],rows)||!value8(element[7],cols)||rows!=1||cols!=4)return false;
        position=id;
    }
    if(position==UINT32_MAX)return false;
    std::string prefix="asb.guard.";while(original.find(prefix)!=std::string_view::npos)prefix+="x";
    std::uint32_t serial=0,components=0;
    for(auto &line:doc.lines){
        RawCall call;std::uint32_t opcode=0,id=0,row=0,column=0;
        if(!rawCall(line,call)||call.name!="@dx.op.storeOutput.f32")continue;
        if(call.args.size()!=5||!value32(call.args[0],opcode)||opcode!=5||!value32(call.args[1],id))return false;
        if(id!=position)continue;
        if(!value32(call.args[2],row)||row||!value8(call.args[3],column)||column>=4)return false;
        if(column>=2)continue;
        if(!begins(call.args[4],"float "))return false;
        const auto scaled="%"+prefix+std::to_string(serial++);
        std::string insertion="  "+scaled+" = fmul float "+call.args[4].substr(6)+", 2.500000e-01\n";
        call.args[4]="float "+scaled;line=insertion+rawRender(call,call.args,{},true);components|=1u<<column;
    }
    if(components!=3)return false;
    for(const auto &line:doc.lines)variant+=line+"\n";
    return true;
}

static bool refreshViewArrayIndexFlag(ModuleText &doc,Fields &entry,const Fields &signatures)
{
    Fields models,model,versions,version;
    std::uint32_t major=0,minor=0;
    if(!doc.get("!dx.shaderModel",models)||models.size()!=1||!doc.get(models[0],model)||model.size()!=3||
        !doc.get("!dx.valver",versions)||versions.size()!=1||!doc.get(versions[0],version)||version.size()!=2||
        !value32(version[0],major)||!value32(version[1],minor))return false;
    const bool hs=model[0]=="!\"hs\"",ds=model[0]=="!\"ds\"",gs=model[0]=="!\"gs\"",vs=model[0]=="!\"vs\"";
    const bool input=gs||((major>1||(major==1&&minor>=4))&&(hs||ds));
    const bool output=vs||hs||ds;
    bool arrayIndex=false;
    for(unsigned i=0;i<2;++i){
        if(!(i?output:input)||signatures[i]=="null")continue;
        Fields rows;if(!doc.get(signatures[i],rows))return false;
        for(const auto &ref:rows){
            Fields row;std::uint32_t kind=0;
            if(!doc.get(ref,row)||row.size()!=11||!value8(row[3],kind))return false;
            arrayIndex|=kind==4||kind==5;
        }
    }
    constexpr std::uint64_t flag=1ull<<9;
    Fields props;
    if(entry[4]!="null"&&!doc.get(entry[4],props))return false;
    if(props.size()%2)return false;
    bool found=false;
    for(std::size_t i=0;i<props.size();i+=2){
        std::uint32_t tag=0;if(!value32(props[i],tag))return false;
        if(tag)continue;
        std::uint64_t flags=0;if(found||!value64(props[i+1],flags))return false;
        props[i+1]="i64 "+std::to_string((flags&~flag)|(arrayIndex?flag:0));found=true;
    }
    if(!found&&arrayIndex)props.insert(props.begin(),{"i32 0","i64 "+std::to_string(flag)});
    if(!props.empty()){
        if(entry[4]=="null")entry[4]=doc.add(props);else doc.set(entry[4],props);
    }
    return true;
}

bool projectSystemLinkageModule(std::string_view original,std::uint32_t linkage,std::string_view semantic,std::string &variant,std::uint32_t *indices,
    const std::vector<std::uint32_t> *outputOrder,bool primitiveId,std::uint32_t rasterStream)
{
    variant.clear();if(indices)*indices=0;
    if(!linkage||linkage&~3u||semantic.empty()||(primitiveId&&(indices||outputOrder||rasterStream>3)))return false;
    ModuleText doc(original);
    Fields entries,entry,signature;
    if(!doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entries[0],entry)||entry.size()!=5||
        (entry[2]!="null"&&(!doc.get(entry[2],signature)||signature.size()!=3)))return false;
    if(entry[2]=="null")return true;
    bool changed=false;
    for(unsigned i=0;i<2;++i){
        if(!(linkage&(1u<<i))||signature[i]=="null")continue;
        Fields rows;if(!doc.get(signature[i],rows))return false;
        bool projected=false;
        for(auto &ref:rows){
            Fields row;std::uint32_t kind=0;
            if(!doc.get(ref,row)||row.size()!=11||!value8(row[3],kind))return false;
            if(primitiveId?kind!=10:(kind!=4&&kind!=5))continue;
            if(primitiveId){
                if(i==1){
                    std::uint32_t stream=0;
                    if(row[10]!="null"){
                        Fields properties;
                        if(!doc.get(row[10],properties)||properties.size()%2)return false;
                        for(std::size_t p=0;p<properties.size();p+=2){
                            std::uint32_t tag=0;
                            if(!value32(properties[p],tag)||(!tag&&!value32(properties[p+1],stream)))return false;
                        }
                    }
                    if(stream!=rasterStream)continue;
                }
                std::uint32_t component=0,count=0,columns=0,start=0;
                if(!value8(row[2],component)||component!=5||!value32(row[6],count)||count!=1||
                    !value8(row[7],columns)||columns!=1||!value32(row[8],start))return false;
                if(start==UINT32_MAX){
                    std::array<unsigned,32> occupied{},interpolation{};
                    for(const auto &other:rows){
                        Fields field;std::uint32_t first=0,n=0,width=0,column=0,mode=0;
                        if(!doc.get(other,field)||field.size()!=11||!value32(field[8],first))return false;
                        if(first==UINT32_MAX)continue;
                        if(!value32(field[6],n)||!value8(field[7],width)||!value8(field[9],column)||!value8(field[5],mode)||
                            first>=32||!n||n>32-first||!width||column>=4||width>4-column)return false;
                        for(unsigned r=first;r<first+n;++r){
                            if(occupied[r]&&interpolation[r]!=mode)interpolation[r]=UINT32_MAX;
                            else interpolation[r]=mode;
                            occupied[r]|=((1u<<width)-1u)<<column;
                        }
                    }
                    unsigned r=0;while(r<32&&(occupied[r]==15||(occupied[r]&&interpolation[r]!=1)))++r;
                    if(r==32)return false;
                    unsigned column=0;while(occupied[r]&(1u<<column))++column;
                    row[8]="i32 "+std::to_string(r);row[9]="i8 "+std::to_string(column);
                }
                row[1]="!\""+std::string(semantic)+"\"";row[5]="i8 1";
            }else{
                if(indices)*indices|=1u<<(kind-4);
                row[1]="!\""+std::string(semantic)+(kind==4?"_LAYER":"_VIEWPORT")+"\"";
            }
            row[3]="i8 0";ref=doc.add(row);projected=true;
        }
        if(i==1&&outputOrder){
            struct OrderedElement {Fields row;std::uint32_t id,first,count;};
            std::vector<OrderedElement> elements;
            for(const auto &ref:rows){
                Fields row;std::uint32_t id=0,count=0,cols=0,start=0,column=0;
                if(!doc.get(ref,row)||row.size()!=11||!value32(row[0],id)||!value32(row[6],count)||
                    !value8(row[7],cols)||!value32(row[8],start)||!value8(row[9],column)||
                    !count||start>=32||count>32-start||!cols||column>=4||cols>4-column)return false;
                const auto first=start*16+(((1u<<cols)-1)<<column);
                elements.push_back({std::move(row),id,first,count});
            }
            Fields reordered;
            std::map<std::uint32_t,std::uint32_t> outputIds;
            for(std::size_t position=0;position<outputOrder->size();){
                const auto it=std::find_if(elements.begin(),elements.end(),[&](const auto &e){return e.first==(*outputOrder)[position];});
                if(it==elements.end()||it->count>outputOrder->size()-position)return false;
                for(std::uint32_t r=0;r<it->count;++r)
                    if((*outputOrder)[position+r]!=it->first+r*16)return false;
                const auto id=static_cast<std::uint32_t>(reordered.size());
                if(!outputIds.emplace(it->id,id).second)return false;
                projected|=it->id!=id;
                it->row[0]="i32 "+std::to_string(id);reordered.push_back(doc.add(it->row));
                position+=it->count;
            }
            if(reordered.size()!=elements.size())return false;
            for(auto &line:doc.lines){
                RawCall call;std::uint32_t id=0;
                if(!rawCall(line,call)||!begins(call.name,"@dx.op.storeOutput."))continue;
                if(call.args.size()!=5||!value32(call.args[1],id))return false;
                const auto found=outputIds.find(id);if(found==outputIds.end())return false;
                if(id!=found->second){
                    call.args[1]="i32 "+std::to_string(found->second);
                    line=rawRender(call,call.args,call.result,true);
                }
            }
            rows=std::move(reordered);
        }
        if(projected){signature[i]=doc.add(rows);changed=true;}
    }
    if(!changed)return true;
    doc.set(entry[2],signature);
    if(!primitiveId&&!refreshViewArrayIndexFlag(doc,entry,signature))return false;
    doc.set(entries[0],entry);
    for(const auto &line:doc.lines)variant+=line+"\n";
    return true;
}

static bool driverConstantLoad(ModuleText &doc,Fields &entry,std::string_view original,const std::string &prefix,
    std::string_view name,std::uint32_t space,std::uint32_t dwords,std::uint32_t minor,
    std::string &types,std::string &declarations,std::string &prolog,std::string &data,std::uint32_t registerRow)
{
    Fields resourceNames,resources,cbvs;
    if(doc.get("!dx.resources",resourceNames)){
        if(resourceNames.size()!=1||entry[3]!=resourceNames[0]||!doc.get(entry[3],resources)||resources.size()!=4)return false;
    }else{
        if(entry[3]!="null")return false;
        resources={"null","null","null","null"};entry[3]=doc.add(resources);
        doc.set("!dx.resources",{entry[3]});
    }
    if(resources[2]!="null"&&!doc.get(resources[2],cbvs))return false;
    std::uint32_t cbufferId=0;
    for(const auto &ref:cbvs){
        Fields row;std::uint32_t id=0,binding=0;
        if(!doc.get(ref,row)||row.size()!=8||!value32(row[0],id)||id==UINT32_MAX||
            !value32(row[3],binding)||binding==space)return false;
        cbufferId=std::max(cbufferId,id+1);
    }
    const auto type="%struct."+prefix+"Constants";
    const auto spaceText=std::to_string(static_cast<std::int32_t>(space)),bytes=std::to_string(dwords*4);
    cbvs.push_back(doc.add({"i32 "+std::to_string(cbufferId),type+"* undef","!\""+std::string(name)+"\"",
        "i32 "+spaceText,"i32 0","i32 1","i32 "+bytes,"null"}));
    if(resources[2]=="null"){resources[2]=doc.add(cbvs);doc.set(entry[3],resources);}
    else doc.set(resources[2],cbvs);
    types=type+" = type { ";
    for(std::uint32_t i=0;i<dwords;++i){if(i)types+=", ";types+="i32";}
    types+=" }\n";
    auto addType=[&](std::string_view typeName,std::string_view body){
        if(original.find(std::string(typeName)+" = type")==std::string_view::npos)
            types+=std::string(typeName)+" = type "+std::string(body)+"\n";
    };
    auto declare=[&](std::string_view function,std::string_view signature){
        if(original.find(std::string(function)+"(")==std::string_view::npos)
            declarations+="declare "+std::string(signature)+"\n";
    };
    addType("%dx.types.Handle","{ i8* }");
    addType("%dx.types.CBufRet.i32","{ i32, i32, i32, i32 }");
    if(minor>=6){
        addType("%dx.types.ResBind","{ i32, i32, i32, i8 }");
        addType("%dx.types.ResourceProperties","{ i32, i32 }");
        declare("@dx.op.createHandleFromBinding","%dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1)");
        declare("@dx.op.annotateHandle","%dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties)");
    }else declare("@dx.op.createHandle","%dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1)");
    declare("@dx.op.cbufferLoadLegacy.i32","%dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32, %dx.types.Handle, i32)");
    const auto handle="%"+prefix+"handle";
    data="%"+prefix+"data";
    if(minor>=6){
        const auto unannotated="%"+prefix+"unannotated";
        prolog+="  "+unannotated+" = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 0, i32 0, i32 "+spaceText+", i8 2 }, i32 0, i1 false)\n";
        prolog+="  "+handle+" = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle "+unannotated+
            ", %dx.types.ResourceProperties { i32 13, i32 "+bytes+" })\n";
    }else prolog+="  "+handle+" = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 "+
        std::to_string(cbufferId)+", i32 0, i1 false)\n";
    prolog+="  "+data+" = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle "+handle+
        ", i32 "+std::to_string(registerRow)+")\n";
    return true;
}

bool projectViewRoutingModule(std::string_view original,ShaderStage stage,const ViewInstanceLocationWire &location,
    std::uint32_t rasterStream,std::uint32_t fragmentIndices,std::string_view fragmentSemantic,
    const StreamOutputWire *streamOutput,std::string &variant)
{
    variant.clear();
    const bool mesh=stage==ShaderStage::Mesh,geometry=stage==ShaderStage::Geometry;
    if(!mesh&&!geometry&&stage!=ShaderStage::Domain&&stage!=ShaderStage::Vertex)return false;
    if(rasterStream==UINT32_MAX){variant.assign(original);return true;}
    if(rasterStream>3||(fragmentIndices&~3u)||(fragmentIndices&&fragmentSemantic.empty()))return false;
    ModuleText doc(original);
    Fields models,model,entries,entry,signatures,outputs;
    std::uint32_t major=0,minor=0;
    if(!doc.get("!dx.shaderModel",models)||models.size()!=1||!doc.get(models[0],model)||model.size()!=3||
        model[0]!="!\""+std::string(stageInfo[static_cast<unsigned>(stage)].name)+"\""||
        !value32(model[1],major)||major!=6||!value32(model[2],minor)||
        !doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entries[0],entry)||entry.size()!=5||
        entry[2]=="null"||!doc.get(entry[2],signatures)||signatures.size()!=3)return false;
    const auto signatureIndex=mesh?2u:1u;
    if(signatures[signatureIndex]!="null"&&!doc.get(signatures[signatureIndex],outputs))return false;
    std::array<std::uint32_t,2> ids{UINT32_MAX,UINT32_MAX},rasterIds{UINT32_MAX,UINT32_MAX},fragmentIds{UINT32_MAX,UINT32_MAX};
    std::array<bool,2> missing{},preserveStream{};
    struct PackedRow {std::uint32_t used=0,firstSystem=4,lastArbitrary=0;bool constant=true;};
    std::map<std::uint32_t,PackedRow> packed;
    std::uint32_t nextId=0,nextRow=0;
    auto semanticName=[&](unsigned i){return i?"SV_ViewportArrayIndex":"SV_RenderTargetArrayIndex";};
    for(auto &ref:outputs){
        Fields row,properties;std::uint32_t id=0,kind=0,rows=0,start=0,stream=0,cols=0,column=0,interpolation=0;
        if(!doc.get(ref,row)||row.size()!=11||!value32(row[0],id)||id==UINT32_MAX||
            !value8(row[3],kind)||!value8(row[5],interpolation)||!value32(row[6],rows)||!value8(row[7],cols)||
            !value32(row[8],start))return false;
        if(!value8(row[9],column)&&!(start==UINT32_MAX&&trim(row[9])=="i8 -1"))return false;
        if(start==UINT32_MAX)column=UINT32_MAX;
        nextId=std::max(nextId,id+1);
        if(row[10]!="null"){
            if(!doc.get(row[10],properties)||properties.size()%2)return false;
            for(std::size_t i=0;i<properties.size();i+=2){
                std::uint32_t tag=0;if(!value32(properties[i],tag))return false;
                if(!tag&&!value32(properties[i+1],stream))return false;
            }
        }
        if(geometry&&stream!=rasterStream)continue;
        const auto mask=column<4&&cols<=4-column?((1u<<cols)-1u)<<column:0u;
        if(kind==4||kind==5){
            const auto i=kind-4;
            if(ids[i]!=UINT32_MAX)return false;
            ids[i]=rasterIds[i]=id;
            if(streamOutput&&streamOutput->count&&mask){
                for(std::uint32_t j=0;j<streamOutput->count;++j){
                    const auto so=streamOutput->entry(j);
                    if(so.stream==stream&&so.reg==start&&(so.mask&mask)){preserveStream[i]=true;break;}
                }
            }
            if(preserveStream[i]){
                row[1]="!\""+std::string(fragmentSemantic)+(i?"_SO_VIEWPORT":"_SO_LAYER")+"\"";
                row[3]="i8 0";ref=doc.add(row);rasterIds[i]=UINT32_MAX;kind=0;
            }
        }
        if(start!=UINT32_MAX){
            if(!mask||rows>UINT32_MAX-start)return false;
            nextRow=std::max(nextRow,start+rows);
            for(std::uint32_t r=0;r<rows;++r){
                auto &p=packed[start+r];p.used|=mask;p.constant&=interpolation==1&&(kind==0||kind==4||kind==5)&&rows==1;
                if(kind)p.firstSystem=std::min(p.firstSystem,column);
                else p.lastArbitrary=std::max(p.lastArbitrary,column+cols);
            }
        }
    }
    const auto index=doc.add({"i32 0"});
    Fields properties={"i32 3","i32 1"};
    if(geometry&&rasterStream)properties.insert(properties.end(),{"i32 0","i32 "+std::to_string(rasterStream)});
    const auto usage=doc.add(properties);
    auto appendOutput=[&](std::string name,std::uint32_t kind){
        std::uint32_t reg=nextRow,column=0;
        for(auto &[r,p]:packed){
            if(!p.constant||p.used==15u)continue;
            const auto first=kind?p.lastArbitrary:0u,last=kind?4u:p.firstSystem;
            for(auto c=first;c<last;++c)if(!(p.used&(1u<<c))){reg=r;column=c;break;}
            if(reg!=nextRow)break;
        }
        if(reg==nextRow)++nextRow;
        auto &p=packed[reg];p.used|=1u<<column;
        if(kind)p.firstSystem=std::min(p.firstSystem,column);
        else p.lastArbitrary=std::max(p.lastArbitrary,column+1);
        const auto id=nextId++;
        outputs.push_back(doc.add({"i32 "+std::to_string(id),"!\""+name+"\"","i8 5","i8 "+std::to_string(kind),
            index,"i8 1","i32 1","i8 1","i32 "+std::to_string(reg),"i8 "+std::to_string(column),usage}));
        return id;
    };
    for(unsigned i=0;i<ids.size();++i){
        if(rasterIds[i]==UINT32_MAX)rasterIds[i]=appendOutput(semanticName(i),i+4);
        if(ids[i]==UINT32_MAX){missing[i]=true;ids[i]=rasterIds[i];}
        if(fragmentIndices&(1u<<i))fragmentIds[i]=appendOutput(std::string(fragmentSemantic)+(i?"_VIEWPORT":"_LAYER"),0);
    }
    if(signatures[signatureIndex]=="null"){
        signatures[signatureIndex]=doc.add(outputs);doc.set(entry[2],signatures);
    }else doc.set(signatures[signatureIndex],outputs);
    std::string prefix="asb.view.routing.";
    while(original.find(prefix)!=std::string_view::npos)prefix+="x";
    std::string types,declarations,prolog,data;
    if(!driverConstantLoad(doc,entry,original,prefix,"ASB_ViewRouting",viewRoutingSpace,2,minor,
        types,declarations,prolog,data))return false;
    if(!refreshViewArrayIndexFlag(doc,entry,signatures))return false;
    doc.set(entries[0],entry);
    const std::string outName=mesh?"@dx.op.storePrimitiveOutput.i32":"@dx.op.storeOutput.i32";
    if(original.find(outName+"(")==std::string_view::npos)
        declarations+=mesh?"declare void @dx.op.storePrimitiveOutput.i32(i32, i32, i32, i8, i32, i32) nounwind\n":
            "declare void @dx.op.storeOutput.i32(i32, i32, i32, i8, i32) nounwind\n";
    const std::array<std::uint32_t,2> offsets{location.layer,location.viewport};
    const std::array<std::string,2> bounds{"%"+prefix+"layers","%"+prefix+"viewports"};
    for(unsigned i=0;i<bounds.size();++i)prolog+="  "+bounds[i]+" = extractvalue %dx.types.CBufRet.i32 "+data+", "+std::to_string(i)+"\n";
    bool inserted=false,inEntry=false;
    std::array<bool,2> written{};
    std::size_t serial=0;
    auto outputStore=[&](std::string &text,std::uint32_t id,std::string_view value,std::string_view primitive){
        text+="  call void "+outName+"(i32 "+std::to_string(mesh?172:5)+", i32 "+std::to_string(id)+
            ", i32 0, i8 0, i32 "+std::string(value)+(mesh?", "+std::string(primitive):"")+")\n";
    };
    auto biased=[&](std::string &text,unsigned i,std::string_view value,std::string_view primitive){
        const auto base="%"+prefix+std::to_string(serial++);
        text+="  "+base+".sum = add i32 "+std::string(value)+", "+std::to_string(offsets[i])+"\n";
        if(fragmentIds[i]!=UINT32_MAX)outputStore(text,fragmentIds[i],base+".sum",primitive);
        text+="  "+base+".valid = icmp ult i32 "+base+".sum, "+bounds[i]+"\n";
        text+="  "+base+".index = select i1 "+base+".valid, i32 "+base+".sum, i32 0\n";
        return base+".index";
    };
    const auto entryStart=entry[0].find('@');
    if(entryStart==std::string::npos)return false;
    const auto entryName=entry[0].substr(entryStart);
    for(auto &line:doc.lines){
        const auto code=rawCode(line);
        if(begins(code,"define ")){
            inEntry=code.find(entryName+"(")!=std::string_view::npos;
            continue;
        }
        if(code=="}"){inEntry=false;continue;}
        if(!inEntry||code.empty())continue;
        if(!inserted&&code.back()!=':'){
            const auto first=static_cast<std::size_t>(&line-doc.lines.data());
            doc.lines.insert(doc.lines.begin()+first,prolog);inserted=true;break;
        }
    }
    if(!inserted)return false;
    inEntry=false;
    for(auto &line:doc.lines){
        const auto code=rawCode(line);
        if(begins(code,"define ")){inEntry=code.find(entryName+"(")!=std::string_view::npos;continue;}
        if(code=="}"){inEntry=false;continue;}
        if(!inEntry||code.empty()||line==prolog)continue;
        RawCall call;
        if(rawCall(line,call)&&call.name==outName){
            std::uint32_t id=0;
            if(call.args.size()!=(mesh?6u:5u)||!value32(call.args[1],id))return false;
            for(unsigned i=0;i<ids.size();++i)if(id==ids[i]&&!missing[i]){
                if(!begins(call.args[4],"i32 "))return false;
                std::string text;
                const auto primitive=mesh?std::string_view(call.args[5]):std::string_view{};
                const auto value=biased(text,i,std::string_view(call.args[4]).substr(4),primitive);
                if(preserveStream[i]){
                    outputStore(text,rasterIds[i],value,primitive);
                    line=text+line;
                }else{
                    call.args[4]="i32 "+value;
                    line=text+rawRender(call,call.args,{},true);
                }
                written[i]=true;break;
            }
            continue;
        }
        bool emit=!mesh&&!geometry&&code=="ret void";
        std::string primitive;
        if(mesh&&call.name=="@dx.op.emitIndices"&&call.args.size()==5){
            primitive=call.args[1];emit=true;
        }
        if(geometry&&(call.name=="@dx.op.emitStream"||call.name=="@dx.op.emitThenCutStream")&&call.args.size()==2){
            std::uint32_t stream=0;if(!value8(call.args[1],stream))return false;
            emit=stream==rasterStream;
        }
        if(emit){
            std::string text;
            for(unsigned i=0;i<ids.size();++i)if(missing[i]){
                const auto value=biased(text,i,"0",primitive);
                outputStore(text,rasterIds[i],value,primitive);
                written[i]=true;
            }
            line=text+line;
        }
    }
    if(!inserted||!written[0]||!written[1])return false;
    bool typesWritten=false,declsWritten=false;
    for(const auto &line:doc.lines){
        const auto code=trim(line);
        if(!typesWritten&&(begins(code,"define ")||begins(code,"declare ")||begins(code,"@"))){variant+=types;typesWritten=true;}
        if(!declsWritten&&(begins(code,"attributes ")||begins(code,"!"))){variant+=declarations;declsWritten=true;}
        if(begins(code,"!dx.rootSignature = "))continue;
        variant+=line+"\n";
    }
    return typesWritten&&declsWritten;
}

bool specializeViewIdModule(std::string_view original,ShaderStage stage,std::uint32_t viewId,std::string &variant)
{
    variant.clear();
    constexpr std::string_view intrinsic="@dx.op.viewID.i32";
    const auto stageIndex=static_cast<unsigned>(stage);
    if(stageIndex>=stageInfo.size()||stage==ShaderStage::Compute||original.find(intrinsic)==std::string_view::npos)return false;
    ModuleText doc(original);Fields models,model,entries,entry,props;
    if(!doc.get("!dx.shaderModel",models)||models.size()!=1||!doc.get(models[0],model)||model.size()!=3||
        model[0]!="!\""+std::string(stageInfo[stageIndex].name)+"\""||
        !doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entries[0],entry)||entry.size()!=5||
        entry[4]=="null"||!doc.get(entry[4],props)||props.size()%2)return false;
    constexpr std::uint64_t viewIdFlag=1ull<<21;
    bool foundFlags=false,changed=false;
    for(std::size_t i=0;i<props.size();i+=2){
        std::uint32_t tag=0;if(!value32(props[i],tag))return false;
        if(tag)continue;
        std::uint64_t flags=0;if(foundFlags||!value64(props[i+1],flags)||!(flags&viewIdFlag))return false;
        props[i+1]="i64 "+std::to_string(flags&~viewIdFlag);foundFlags=true;
    }
    if(!foundFlags)return false;
    for(auto &line:doc.lines){
        const auto code=rawCode(line);
        if(code.find(intrinsic)==std::string_view::npos)continue;
        if(begins(code,"declare i32 @dx.op.viewID.i32(i32)")){line.clear();continue;}
        RawCall call;std::uint32_t opcode=0;
        if(!rawCall(line,call)||call.name!=intrinsic||call.type!="i32"||call.result.empty()||
            call.args.size()!=1||!value32(call.args[0],opcode)||opcode!=138)return false;
        line="  "+call.result+" = add i32 0, "+std::to_string(viewId);changed=true;
    }
    if(!changed)return false;
    doc.set(entry[4],props);
    if(doc.has("!dx.viewIdState")){
        Fields refs,state,fields;
        if(!doc.get("!dx.viewIdState",refs)||refs.size()!=1||!doc.get(refs[0],state)||state.size()!=1)return false;
        auto text=trim(state[0]);const auto split=text.find(" x i32] [");
        std::uint32_t count=0;
        if(!begins(text,"[")||split==std::string_view::npos||text.back()!=']'||
            !number(text.substr(1,split-1),count)||
            !tuple("!{"+std::string(text.substr(split+9,text.size()-split-10))+"}",fields)||fields.size()!=count)return false;
        std::vector<std::uint32_t> words;words.reserve(fields.size());
        for(const auto &field:fields){std::uint32_t v=0;if(!value32(field,v))return false;words.push_back(v);}
        std::vector<std::uint32_t> compact;
        std::size_t cursor=0;
        auto readCount=[&](std::uint32_t &v){
            if(cursor==words.size()||words[cursor]>128)return false;
            v=words[cursor++];compact.push_back(v);return true;
        };
        auto matrix=[&](std::uint32_t rows,std::uint32_t columns,bool view){
            const std::size_t stride=(columns+31)/32,skip=view?stride:0,size=rows*stride;
            if(skip>words.size()-cursor||size>words.size()-cursor-skip)return false;
            cursor+=skip;compact.insert(compact.end(),words.begin()+cursor,words.begin()+cursor+size);cursor+=size;return true;
        };
        std::uint32_t inputs=0,firstOutputs=0;
        if(!readCount(inputs))return false;
        for(unsigned stream=0;stream<(stage==ShaderStage::Geometry?4u:1u);++stream){
            std::uint32_t outputs=0;
            if(!readCount(outputs)||!matrix(inputs,outputs,true))return false;
            if(!stream)firstOutputs=outputs;
        }
        if(stage==ShaderStage::Hull||stage==ShaderStage::Mesh||stage==ShaderStage::Domain){
            std::uint32_t patch=0;if(!readCount(patch))return false;
            if(stage==ShaderStage::Domain){if(!matrix(patch,firstOutputs,false))return false;}
            else if(!matrix(inputs,patch,true))return false;
        }
        if(cursor!=words.size())return false;
        std::string data="["+std::to_string(compact.size())+" x i32] [";
        for(std::size_t i=0;i<compact.size();++i){if(i)data+=", ";data+="i32 "+std::to_string(static_cast<std::int32_t>(compact[i]));}
        data+="]";doc.set(refs[0],{data});
    }
    for(const auto &line:doc.lines)variant+=line+"\n";
    return true;
}


bool shaderEntryPointName(std::string_view original,std::string &name)
{
    name.clear();ModuleText doc(original);Fields entries,entry;
    if(!doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entries[0],entry)||entry.size()!=5)
        return false;
    auto value=std::string_view(entry[1]);
    if(value.size()<4||!begins(value,"!\"")||value.back()!='"')return false;
    value.remove_prefix(2);value.remove_suffix(1);
    auto hex=[](char c)->int{
        if(c>='0'&&c<='9')return c-'0';
        if(c>='a'&&c<='f')return c-'a'+10;
        if(c>='A'&&c<='F')return c-'A'+10;
        return -1;
    };
    while(!value.empty()){
        if(value.front()=='\\'){
            if(value.size()<3)return false;
            const auto high=hex(value[1]),low=hex(value[2]);
            if(high<0||low<0||!(high||low))return false;
            name.push_back(char(high*16+low));value.remove_prefix(3);
        }else{name.push_back(value.front());value.remove_prefix(1);}
    }
    return !name.empty();
}

static bool normalizeLegacyTessellationStage(ModuleText &doc,const Fields &entry,ShaderStage stage);

namespace {
bool combineLegacyTailDispatch(ModuleText &doc)
{
    constexpr std::string_view definition="define internal void @dx.fb.";
    constexpr std::string_view suffix="() alwaysinline {";
    constexpr std::string_view dispatcher="@asb.interface.tail.dispatch";
    constexpr std::size_t subroutineNestingLimit=32;
    struct Body {
        std::size_t begin=0,end=0;
        std::map<std::string,std::string,std::less<>> locals;
        std::set<std::string,std::less<>> returnBlocks;
        std::map<std::size_t,std::size_t> calls;
        std::set<std::size_t> terminators;
    };
    std::vector<Body> bodies;
    std::map<std::string,std::size_t,std::less<>> names;
    std::set<std::string,std::less<>> types;
    const auto identifier=[](std::string_view name){
        return !name.empty()&&std::all_of(name.begin(),name.end(),rawIdentifierChar);
    };
    if(std::any_of(doc.lines.begin(),doc.lines.end(),[&](const auto &line){return rawCode(line).find(dispatcher)!=std::string_view::npos;}))return false;
    for(std::size_t i=0;i<doc.lines.size();++i){
        const auto line=rawCode(doc.lines[i]);
        const auto type=line.find(" = type ");
        if(begins(line,"%")&&type!=std::string_view::npos)types.emplace(line.substr(0,type));
        if(!begins(line,definition))continue;
        if(line.size()<=definition.size()+suffix.size()||line.substr(line.size()-suffix.size())!=suffix)return false;
        const auto name=line.substr(sizeof("define internal void ")-1,line.size()-(sizeof("define internal void ")-1)-suffix.size());
        if(!identifier(name.substr(1))||!names.emplace(std::string(name),bodies.size()).second)return false;
        Body body;body.begin=i;
        while(++i<doc.lines.size()&&rawCode(doc.lines[i])!="}"){}
        if(i==doc.lines.size())return false;
        body.end=i;bodies.push_back(std::move(body));
    }
    if(bodies.size()<2)return false;
    const auto localPrefix=[](std::size_t index){return "%asb.iface."+std::to_string(index)+".";};
    const auto nextInstruction=[&](std::size_t line,std::size_t end){
        while(++line<end&&rawCode(doc.lines[line]).empty()){}
        return line;
    };
    for(std::size_t index=0;index<bodies.size();++index){
        auto &body=bodies[index];
        for(std::size_t i=body.begin+1;i<body.end;++i){
            const auto line=rawCode(doc.lines[i]);
            if(line.empty())continue;
            if(line.find(" alloca ")!=std::string_view::npos||line.find("blockaddress(")!=std::string_view::npos||
                line.find("%\"")!=std::string_view::npos)return false;
            if(line.find("call ")!=std::string_view::npos&&!begins(line,"call void @dx.fb.")){
                RawCall call;if(!rawCall(line,call))return false;
            }
            std::string name;
            if(line.back()==':'){
                name="%"+std::string(line.substr(0,line.size()-1));
                const auto next=nextInstruction(i,body.end);
                if(next<body.end&&rawCode(doc.lines[next])=="ret void")body.returnBlocks.insert(name);
            }else if(begins(line,"%")){
                const auto eq=line.find(" = ");
                if(eq==std::string_view::npos)return false;
                name=std::string(line.substr(0,eq));
            }
            if(!name.empty()&&(!identifier(std::string_view(name).substr(1))||types.count(name)||
                !body.locals.emplace(name,localPrefix(index)+name.substr(1)).second))return false;
        }
        if(!body.locals.count("%entry"))return false;
    }
    std::vector<std::size_t> incoming(bodies.size());
    std::map<std::size_t,std::size_t> entries;
    std::size_t bodyIndex=0;bool sourceSubroutine=false;
    for(std::size_t i=0;i<doc.lines.size();++i){
        while(bodyIndex<bodies.size()&&i>bodies[bodyIndex].end)++bodyIndex;
        const bool inside=bodyIndex<bodies.size()&&i>=bodies[bodyIndex].begin&&i<=bodies[bodyIndex].end;
        const auto line=rawCode(doc.lines[i]);
        if(begins(line,"define "))sourceSubroutine=line.find("@dx.label.")!=std::string_view::npos;
        if(inside&&(i==bodies[bodyIndex].begin||i==bodies[bodyIndex].end))continue;
        if(line.find("@dx.fb.")==std::string_view::npos)continue;
        if(!begins(line,"call void @dx.fb.")||line.size()<2||line.substr(line.size()-2)!="()")return false;
        const auto found=names.find(line.substr(sizeof("call void ")-1,line.size()-(sizeof("call void ")-1)-2));
        if(found==names.end())return false;
        if(!inside){if(sourceSubroutine)return false;entries.emplace(i,found->second);continue;}
        auto &body=bodies[bodyIndex];
        const auto next=nextInstruction(i,body.end);
        if(next==body.end)return false;
        const auto after=rawCode(doc.lines[next]);
        if(after!="ret void"&&(!begins(after,"br label ")||!body.returnBlocks.count(after.substr(sizeof("br label ")-1))))return false;
        const auto end=nextInstruction(next,body.end);
        if(end<body.end&&rawCode(doc.lines[end]).back()!=':')return false;
        body.calls.emplace(i,found->second);body.terminators.insert(next);++incoming[found->second];
    }
    if(entries.empty())return false;
    const bool shared=std::any_of(incoming.begin(),incoming.end(),[](auto count){return count>1;});
    std::vector<std::size_t> ready;
    for(std::size_t i=0;i<incoming.size();++i)if(!incoming[i])ready.push_back(i);
    for(std::size_t i=0;i<ready.size();++i)
        for(const auto &[line,target]:bodies[ready[i]].calls)if(!--incoming[target])ready.push_back(target);
    if(ready.size()!=bodies.size())return false;
    std::vector<std::size_t> minimum(bodies.size(),SIZE_MAX),maximum(bodies.size());
    for(const auto &[line,target]:entries)minimum[target]=maximum[target]=1;
    for(const auto index:ready){
        if(!maximum[index])continue;
        for(const auto &[line,target]:bodies[index].calls){
            minimum[target]=std::min(minimum[target],minimum[index]+1);
            maximum[target]=std::max(maximum[target],maximum[index]+1);
        }
    }
    const bool deep=*std::max_element(maximum.begin(),maximum.end())>subroutineNestingLimit;
    if(!shared&&!deep)return false;
    bool variableDepth=false;
    if(deep)for(std::size_t i=0;i<maximum.size();++i)
        if(maximum[i]&&minimum[i]!=maximum[i]){variableDepth=true;break;}
    std::string combined="define internal void "+std::string(dispatcher)+"(i32 %asb.iface.selector) alwaysinline {\nentry:\n";
    if(variableDepth)combined+="  %asb.iface.depth = alloca i32\n  store i32 1, i32* %asb.iface.depth\n";
    combined+="  switch i32 %asb.iface.selector, label %asb.iface.default [\n";
    for(std::size_t i=0;i<bodies.size();++i)
        combined+="    i32 "+std::to_string(i)+", label "+localPrefix(i)+"entry\n";
    combined+="  ]\nasb.iface.default:\n  ret void\n";
    for(std::size_t index=0;index<bodies.size();++index){
        const auto &body=bodies[index];
        for(std::size_t i=body.begin+1;i<body.end;++i){
            const auto line=rawCode(doc.lines[i]);
            if(line.empty()||body.terminators.count(i))continue;
            if(const auto call=body.calls.find(i);call!=body.calls.end()){
                if(variableDepth){
                    const auto depth="%asb.iface.current."+std::to_string(i),allowed="%asb.iface.allowed."+std::to_string(i),
                        next="%asb.iface.next."+std::to_string(i);
                    combined+="  "+depth+" = load i32, i32* %asb.iface.depth\n";
                    combined+="  "+allowed+" = icmp ult i32 "+depth+", "+std::to_string(subroutineNestingLimit)+"\n";
                    combined+="  "+next+" = add i32 "+depth+", 1\n  store i32 "+next+", i32* %asb.iface.depth\n";
                    combined+="  br i1 "+allowed+", label "+localPrefix(call->second)+"entry, label %asb.iface.default\n";
                }else if(maximum[index]>=subroutineNestingLimit)combined+="  ret void\n";
                else combined+="  br label "+localPrefix(call->second)+"entry\n";
                continue;
            }
            if(line.back()==':'){
                const auto label=body.locals.find("%"+std::string(line.substr(0,line.size()-1)));
                if(label==body.locals.end())return false;
                combined+=label->second.substr(1)+":\n";continue;
            }
            combined+="  ";
            for(std::size_t offset=0;offset<line.size();){
                if(line[offset]=='%'){
                    auto end=offset+1;while(end<line.size()&&rawIdentifierChar(line[end]))++end;
                    const auto token=line.substr(offset,end-offset);const auto found=body.locals.find(token);
                    if(found!=body.locals.end())combined+=found->second;else combined.append(token);
                    offset=end;
                }else combined+=line[offset++];
            }
            combined+="\n";
        }
    }
    combined+="}";
    for(const auto &[line,target]:entries)
        doc.lines[line]="  call void "+std::string(dispatcher)+"(i32 "+std::to_string(target)+")";
    for(const auto &body:bodies)
        for(std::size_t i=body.begin;i<=body.end;++i)doc.lines[i].clear();
    doc.lines[bodies.front().begin]=std::move(combined);
    return true;
}

bool widenLegacyFloatTemporaries(ModuleText &doc)
{
    struct Conversion {std::size_t index,uses=0,extension=0;};
    constexpr std::string_view narrow=" = fptrunc float ",suffix=" to half";
    std::map<std::string,Conversion,std::less<>> conversions;
    bool changed=false;
    std::size_t begin=0;
    for(std::size_t i=0;i<doc.lines.size();++i){
        const auto code=rawCode(doc.lines[i]);
        if(begins(code,"define ")){begin=i+1;conversions.clear();continue;}
        const auto at=code.find(narrow);
        if(at!=std::string_view::npos&&code.substr(code.size()-suffix.size())==suffix)
            conversions.emplace(std::string(code.substr(0,at)),Conversion{i});
        if(code!="}"||conversions.empty())continue;
        for(auto j=begin;j<i;++j){
            const auto line=rawCode(doc.lines[j]);
            const auto eq=line.find(" = ");
            const auto op=eq==std::string_view::npos?line:line.substr(eq+3);
            rawReferences(op,[&](std::string_view ref){
                const auto found=conversions.find(ref);
                if(found==conversions.end())return;
                ++found->second.uses;
                if(eq!=std::string_view::npos&&op=="fpext half "+found->first+" to float")found->second.extension=j;
            });
        }
        for(const auto &[name,conversion]:conversions){
            if(conversion.uses!=1||!conversion.extension)continue;
            const auto source=rawCode(doc.lines[conversion.index]);
            const auto operand=name.size()+narrow.size();
            const auto value=source.substr(operand,source.size()-operand-suffix.size());
            const auto destination=rawCode(doc.lines[conversion.extension]);
            doc.lines[conversion.index]="  "+name+" = bitcast float "+std::string(value)+" to i32";
            doc.lines[conversion.extension]="  "+std::string(destination.substr(0,destination.find(" = ")))+" = bitcast i32 "+name+" to float";
            changed=true;
        }
        conversions.clear();
    }
    return changed;
}

bool normalizeLegacyTextureAccess(ModuleText &doc,const Fields &resources,bool &changed)
{
    std::map<std::pair<unsigned,unsigned>,unsigned> kinds;
    for(unsigned cls=0;cls<2;++cls){
        if(resources[cls]=="null")continue;
        Fields ranges;
        if(!doc.get(resources[cls],ranges))return false;
        for(const auto &ref:ranges){
            Fields row;std::uint32_t id=0,kind=0;
            if(!doc.get(ref,row)||row.size()<7||!value32(row[0],id)||!value32(row[6],kind))return false;
            if(kind>=1&&kind<=9)kinds[{cls,id}]=kind;
        }
    }
    if(kinds.empty())return true;
    std::map<std::string,unsigned,std::less<>> handles,dimensions;
    for(auto &line:doc.lines){
        const auto code=rawCode(line);
        if(begins(code,"define ")){handles.clear();dimensions.clear();continue;}
        constexpr std::string_view extract=" = extractvalue %dx.types.Dimensions ";
        const auto at=code.find(extract);
        if(at!=std::string_view::npos){
            const auto args=code.substr(at+extract.size());
            const auto comma=args.find(',');
            const auto found=dimensions.find(trim(args.substr(0,comma)));
            std::uint32_t lane=0;
            if(found!=dimensions.end()&&comma!=std::string_view::npos&&
                number(args.substr(comma+1),lane)&&lane>=found->second&&lane<3){
                line="  "+std::string(code.substr(0,at))+" = add i32 0, 0";
                changed=true;
            }
            continue;
        }
        RawCall call;
        if(!rawCall(line,call)||call.result.empty()||call.args.size()<2)continue;
        if(call.name=="@dx.op.createHandle"&&call.args.size()==5){
            std::uint32_t cls=0,id=0;
            if(!value8(call.args[1],cls)||!value32(call.args[2],id))return false;
            const auto found=kinds.find({cls,id});
            if(found!=kinds.end())handles["%dx.types.Handle "+call.result]=found->second;
            continue;
        }
        const auto found=handles.find(call.args[1]);
        if(found==handles.end())continue;
        const auto kind=found->second;
        if(call.name=="@dx.op.getDimensions"){
            if(kind==1)dimensions[call.result]=1;
            else if(kind==2||kind==3||kind==5||kind==6)dimensions[call.result]=2;
        }else if((kind==5||kind==9)&&begins(call.name,"@dx.op.sample")&&call.args.size()>=10){
            bool rewrite=false;
            for(unsigned i=7;i<10;++i){
                if(call.args[i]!="i32 0")continue;
                call.args[i]="i32 undef";rewrite=true;
            }
            if(rewrite){line=rawRender(call,call.args,call.result,true);changed=true;}
        }
    }
    return true;
}
}

bool projectLegacyRegisterLinkageModule(std::string_view original,ShaderStage stage,std::string &variant,std::uint32_t &interfaceLayout)
{
    variant.clear();interfaceLayout=0;ModuleText doc(original);Fields entries,entry,signatures,elements;
    if(!doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entries[0],entry)||entry.size()!=5)return false;
    const auto arrayType=[](Fields &field,std::uint32_t count,std::string_view suffix){
        const std::string_view type=field[1];
        if(type.size()<=suffix.size()||type.substr(type.size()-suffix.size())!=suffix)return false;
        const auto element=type.substr(0,type.size()-suffix.size());
        if(begins(element,"["))return true;
        if(!begins(element,"%"))return false;
        field[1]="["+std::to_string(count)+" x "+std::string(element)+"]"+std::string(suffix);
        return true;
    };
    bool textureAccess=false;
    if(entry[3]!="null"){
        Fields resources,cbuffers;
        if(!doc.get(entry[3],resources)||resources.size()!=4)return false;
        if((original.find("@dx.op.getDimensions(")!=std::string_view::npos||original.find("@dx.op.sample")!=std::string_view::npos)&&
            !normalizeLegacyTextureAccess(doc,resources,textureAccess))return false;
        if(resources[2]!="null"){
            if(!doc.get(resources[2],cbuffers))return false;
            for(const auto &ref:cbuffers){
                Fields field;std::uint32_t space=0,reg=0,count=0,bytes=0;
                if(!doc.get(ref,field)||field.size()!=8||!value32(field[3],space)||!value32(field[4],reg)||
                    !value32(field[5],count)||!value32(field[6],bytes))return false;
                if(!space&&reg==14&&count==1&&bytes==253u*32u)interfaceLayout=1;
            }
            if(interfaceLayout){
                for(const auto &ref:cbuffers){
                    Fields field;std::uint32_t space=0,reg=0,count=0;
                    if(!doc.get(ref,field)||!value32(field[3],space)||!value32(field[4],reg)||
                        !value32(field[5],count))return false;
                    if(space!=1)continue;
                    if(reg||count!=14)return false;
                    if(!arrayType(field,count," addrspace(2)* undef"))return false;
                    doc.set(ref,field);
                }
            }
        }
        if(interfaceLayout&&resources[0]!="null"){
            Fields srvs;std::vector<std::uint32_t> spaces;
            if(!doc.get(resources[0],srvs))return false;
            for(const auto &ref:srvs){
                Fields field;std::uint32_t space=0,reg=0,count=0;
                if(!doc.get(ref,field)||field.size()<6||!value32(field[3],space)||
                    !value32(field[4],reg)||!value32(field[5],count))return false;
                if(space){
                    if(reg||count!=128||!arrayType(field,count," addrspace(1)* undef"))return false;
                    doc.set(ref,field);
                    spaces.push_back(space);
                }
            }
            std::sort(spaces.begin(),spaces.end());
            for(std::size_t i=0;i<spaces.size();++i)
                if(spaces[i]!=i+1)return false;
            if(spaces.size()>=UINT32_MAX)return false;
            interfaceLayout+=static_cast<std::uint32_t>(spaces.size());
        }
        if(interfaceLayout&&resources[3]!="null"){
            Fields samplers;
            if(!doc.get(resources[3],samplers))return false;
            for(const auto &ref:samplers){
                Fields field;std::uint32_t space=0,reg=0,count=0;
                if(!doc.get(ref,field)||field.size()!=8||!value32(field[3],space)||
                    !value32(field[4],reg)||!value32(field[5],count))return false;
                if(!space)continue;
                if(space>2||reg||count!=16||!arrayType(field,count," addrspace(1)* undef"))return false;
                doc.set(ref,field);
            }
        }
    }
    const bool widened=original.find("fptrunc float ")!=std::string_view::npos&&widenLegacyFloatTemporaries(doc);
    if(stage==ShaderStage::Compute&&!interfaceLayout&&!textureAccess&&!widened)return true;
    if(interfaceLayout){
        for(auto &line:doc.lines){
            if(!begins(line,"define internal void @dx.fb.")&&!begins(line,"define internal void @dx.label."))continue;
            const auto brace=line.rfind('{');
            if(brace==std::string::npos)return false;
            line.insert(brace,"alwaysinline ");
        }
    }
    if(entry[4]!="null"){
        Fields props;
        if(!doc.get(entry[4],props)||props.size()%2)return false;
        for(std::size_t i=0;i<props.size();i+=2){
            if(props[i]!="i32 0")continue;
            std::uint64_t flags=0;
            if(!value64(props[i+1],flags))return false;
            constexpr auto lowPrecisionPresent=UINT64_C(1)<<5;
            if(flags&lowPrecisionPresent){
                props[i+1]="i64 "+std::to_string(flags&~lowPrecisionPresent);
                doc.set(entry[4],props);
            }
            break;
        }
    }
    bool frontFace=false;
    if(entry[2]!="null"){
        if(!doc.get(entry[2],signatures)||signatures.size()!=3)return false;
        for(unsigned slot=0;slot<signatures.size();++slot){
            if((slot==0&&stage==ShaderStage::Vertex)||signatures[slot]=="null")continue;
            if(!doc.get(signatures[slot],elements))return false;
            std::array<std::uint32_t,32> rowInterpolation{};
            if(slot==0&&stage==ShaderStage::Fragment){
                for(const auto &ref:elements){
                    Fields field;std::uint32_t rows=0,reg=0,mode=0;
                    if(!doc.get(ref,field)||field.size()!=11||!value8(field[5],mode)||
                        !value32(field[6],rows)||!value32(field[8],reg))return false;
                    if(!mode||reg==UINT32_MAX)continue;
                    if(!rows||reg>=32||rows>32-reg)return false;
                    for(unsigned i=0;i<rows;++i){
                        if(rowInterpolation[reg+i]&&rowInterpolation[reg+i]!=mode)return false;
                        rowInterpolation[reg+i]=mode;
                    }
                }
            }
            for(const auto &ref:elements){
                Fields field;std::uint32_t kind=0,rows=0,cols=0,reg=0,col=0;
                if(!doc.get(ref,field)||field.size()!=11||!value8(field[3],kind))return false;
                frontFace|=kind==13;
                if(slot==1&&stage==ShaderStage::Fragment){
                    if(kind==14||kind==17||kind==18||kind==19){
                        Fields indices;std::uint32_t index=0;
                        if(!doc.get(field[4],indices)||indices.size()!=1||!value32(indices[0],index))return false;
                        if(index==UINT32_MAX){
                            field[4]=doc.add({"i32 0"});
                            doc.set(ref,field);
                        }
                    }
                    continue;
                }
                if(kind&&kind!=6&&kind!=7)continue;
                if(!value32(field[6],rows)||!value8(field[7],cols)||!value32(field[8],reg)||!value8(field[9],col)||
                    !rows||reg>=32||rows>32-reg||col>=4||!cols||cols>4-col)return false;
                if(slot==0&&stage==ShaderStage::Fragment&&!kind){
                    std::uint32_t mode=0,id=0,type=0;
                    if(!value8(field[5],mode)||!value32(field[0],id)||!value8(field[2],type))return false;
                    if(!mode){
                        for(const auto &line:doc.lines){
                            RawCall call;std::uint32_t input=0;
                            if(rawCall(line,call)&&call.args.size()>1&&
                                (begins(call.name,"@dx.op.loadInput.")||begins(call.name,"@dx.op.evalSnapped.")||
                                 begins(call.name,"@dx.op.evalCentroid.")||begins(call.name,"@dx.op.evalSampleIndex.")||
                                 begins(call.name,"@dx.op.attributeAtVertex."))&&value32(call.args[1],input)&&input==id)return false;
                        }
                        for(unsigned i=0;i<rows;++i){
                            const auto existing=rowInterpolation[reg+i];
                            if(existing&&mode&&existing!=mode)return false;
                            if(existing)mode=existing;
                        }
                        if(!mode)mode=type==8||type==9||type==10?2u:1u;
                        field[5]="i8 "+std::to_string(mode);
                    }
                }
                Fields indices;
                for(unsigned i=0;i<rows;++i)
                    indices.push_back("i32 "+std::to_string(kind?(reg+i)*4+col:reg+i));
                if(!kind)field[1]="!\"ASB_REGISTER_"+std::string(1,static_cast<char>('A'+col))+"\"";
                field[4]=doc.add(indices);
                doc.set(ref,field);
            }
        }
    }
    if((stage==ShaderStage::Hull||stage==ShaderStage::Domain)&&!normalizeLegacyTessellationStage(doc,entry,stage))return false;
    if(frontFace){
        Fields validator,version;std::uint32_t major=0,minor=0;
        if(!doc.get("!dx.valver",validator)||validator.size()!=1||!doc.get(validator[0],version)||
            version.size()!=2||!value32(version[0],major)||!value32(version[1],minor))return false;
        if(major==1&&minor<2)doc.set("!dx.valver",{doc.add({"i32 1","i32 2"})});
    }
    if(original.find("@dx.icb = internal addrspace(5) constant ")!=std::string_view::npos){
        constexpr std::string_view space=" addrspace(5)";
        for(auto &line:doc.lines){
            if(begins(line,"!")||begins(line,";"))continue;
            for(auto pos=line.find(space);pos!=std::string::npos;pos=line.find(space,pos))
                line.erase(pos,space.size());
        }
    }
    if(interfaceLayout)combineLegacyTailDispatch(doc);
    for(const auto &line:doc.lines)variant+=line+"\n";
    return true;
}

bool shaderSignatureOrder(std::string_view original,bool output,std::vector<std::uint32_t> &order)
{
    order.clear();ModuleText doc(original);Fields entries,entry,signatures,elements;
    if(!doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entries[0],entry)||entry.size()!=5||
        !doc.get(entry[2],signatures)||signatures.size()!=3||!doc.get(signatures[output?1:0],elements))return false;
    for(const auto &ref:elements){
        Fields element;std::uint32_t kind=0,rows=0,cols=0,startRow=0,startCol=0;
        if(!doc.get(ref,element)||element.size()!=11||!value8(element[3],kind))return false;
        if(kind==10)continue;
        if(!value32(element[6],rows)||!value8(element[7],cols)||!value32(element[8],startRow)||
            !value8(element[9],startCol)||!rows||!cols||startRow>=32||rows>32-startRow||
            startCol>=4||cols>4-startCol)return false;
        const auto mask=((1u<<cols)-1)<<startCol;
        for(std::uint32_t i=0;i<rows;++i)order.push_back((startRow+i)*16+mask);
    }
    return !order.empty();
}

bool rasterInputProjectionPlan(std::string_view original,std::vector<RasterInputProjection> &projections,
    std::vector<RasterInputInterpolation> &interpolation,bool interpolationOnly,bool acceptEither)
{
    projections.clear();interpolation.clear();
    ModuleText doc(original);Fields models,model,entries,entry,signatures,elements;
    if(!doc.get("!dx.shaderModel",models)||models.size()!=1||!doc.get(models[0],model)||model.size()!=3||model[0]!="!\"ps\""||
        !doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entries[0],entry)||entry.size()!=5)return false;
    if(entry[2]=="null")return interpolationOnly||acceptEither;
    if(!doc.get(entry[2],signatures)||signatures.size()!=3)return false;
    if(signatures[0]=="null")return interpolationOnly||acceptEither;
    if(!doc.get(signatures[0],elements))return false;
    struct Input {std::string name;Fields indices;std::uint32_t type=0,kind=0,mode=0,rows=0,cols=0;};
    std::map<std::uint32_t,Input> inputs;
    for(const auto &ref:elements){
        Fields element,indices;std::uint32_t id=0;
        Input input;
        if(!doc.get(ref,element)||element.size()!=11||!value32(element[0],id)||!value8(element[2],input.type)||
            !value8(element[3],input.kind)||!doc.get(element[4],indices)||!value8(element[5],input.mode)||
            !value32(element[6],input.rows)||!value8(element[7],input.cols)||indices.size()!=input.rows||
            !begins(element[1],"!\"")||element[1].size()<3||element[1].back()!='"')return false;
        input.name=element[1].substr(2,element[1].size()-3);input.indices=std::move(indices);
        if(input.kind==28){
            if(input.rows!=1||input.cols!=3||input.type!=9||input.mode<2||input.mode>7)return false;
            RasterInputProjection p{};p.barycentric=true;p.inputId=id;p.componentType=input.type;p.interpolation=input.mode;
            projections.push_back(std::move(p));
        }else for(const auto &index:input.indices){
            std::uint32_t n=0;if(!value32(index,n))return false;
            interpolation.push_back({input.name,n,input.mode});
        }
        if(!inputs.emplace(id,std::move(input)).second)return false;
    }
    for(const auto &line:doc.lines){
        RawCall call;
        if(!rawCall(line,call)||!begins(call.name,"@dx.op.attributeAtVertex."))continue;
        std::uint32_t op=0,id=0,row=0,col=0,vertex=0;
        if(call.args.size()!=5||!value32(call.args[0],op)||op!=137||!value32(call.args[1],id)||
            !value32(call.args[2],row)||!value8(call.args[3],col)||!value8(call.args[4],vertex)||vertex>2)return false;
        const auto it=inputs.find(id);
        if(it==inputs.end()||it->second.kind||it->second.mode!=1||row>=it->second.rows||col>=it->second.cols)return false;
        const auto &in=it->second;std::uint32_t index=0;
        if(!value32(in.indices[row],index))return false;
        if(std::any_of(projections.begin(),projections.end(),[&](const auto &p){return !p.barycentric&&p.inputId==id&&p.row==row&&p.column==col&&p.vertex==vertex;}))continue;
        RasterInputProjection p{};p.sourceName=in.name;p.sourceIndex=index;p.inputId=id;p.row=row;p.column=col;
        p.vertex=vertex;p.componentType=in.type;p.interpolation=1;projections.push_back(std::move(p));
    }
    return acceptEither||(interpolationOnly?projections.empty():!projections.empty());
}

bool rebindRasterInputModule(std::string_view original,const std::vector<RasterInputProjection> &locations,std::string &variant,bool passthrough)
{
    variant.clear();if(locations.empty())return false;
    ModuleText doc(original);Fields entries,entry,signatures;
    if(!doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entries[0],entry)||entry.size()!=5||
        !doc.get(entry[2],signatures)||signatures.size()!=3)return false;
    const auto equalName=[](std::string_view a,std::string_view b){
        const auto lower=[](char c){return c>='A'&&c<='Z'?char(c-'A'+'a'):c;};
        return a.size()==b.size()&&std::equal(a.begin(),a.end(),b.begin(),[&](char x,char y){return lower(x)==lower(y);});
    };
    for(unsigned slot=0;slot<(passthrough?2u:1u);++slot){
        Fields elements;
        if(!doc.get(signatures[slot],elements))return false;
        std::vector<bool> found(locations.size());
        for(const auto &ref:elements){
            Fields row,indices;std::uint32_t start=0,rows=0,cols=0;
            if(!doc.get(ref,row)||row.size()!=11||!value32(row[8],start))return false;
            if(start==UINT32_MAX)continue;
            if(!value32(row[6],rows)||!value8(row[7],cols)||!doc.get(row[4],indices)||
                !rows||rows!=indices.size()||!cols||cols>4||!begins(row[1],"!\"")||row[1].size()<3||row[1].back()!='"')return false;
            const auto name=std::string_view(row[1]).substr(2,row[1].size()-3);
            std::uint32_t firstReg=0,firstCol=0;
            for(unsigned r=0;r<rows;++r){
                std::uint32_t index=0;if(!value32(indices[r],index))return false;
                const auto it=std::find_if(locations.begin(),locations.end(),[&](const auto &v){
                    return v.sourceIndex==index&&equalName(v.sourceName,name);
                });
                if(it==locations.end()||it->reg>=32||!it->mask||found[it-locations.begin()])return false;
                unsigned col=0;while(col<4&&!(it->mask&(1u<<col)))++col;
                if(col>=4||cols>4-col||it->mask!=((1u<<cols)-1)<<col)return false;
                if(!r){firstReg=it->reg;firstCol=col;}
                else if(it->reg!=firstReg+r||col!=firstCol)return false;
                found[it-locations.begin()]=true;
            }
            row[8]="i32 "+std::to_string(firstReg);row[9]="i8 "+std::to_string(firstCol);
            doc.set(ref,row);
        }
        if(std::find(found.begin(),found.end(),false)!=found.end())return false;
    }
    for(const auto &line:doc.lines)variant+=line+"\n";
    return true;
}

bool projectRasterInputModule(std::string_view original,std::vector<RasterInputProjection> &projections,std::string &variant,bool allocateInputs)
{
    variant.clear();if(projections.empty())return false;
    ModuleText doc(original);Fields entries,entry,signatures,elements;
    if(!doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entries[0],entry)||entry.size()!=5||
        !doc.get(entry[2],signatures)||signatures.size()!=3||!doc.get(signatures[0],elements))return false;
    std::map<std::uint32_t,std::string> refs;
    bool native16=false;
    if(allocateInputs&&!shaderNativeLowPrecision(doc,entry,native16))return false;
    ProjectedInputPacking packing(native16);
    std::uint32_t nextId=0,inputScalars=0;
    for(const auto &ref:elements){
        Fields element;std::uint32_t id=0,reg=0,rows=0;
        if(!doc.get(ref,element)||element.size()!=11||!value32(element[0],id)||id>=UINT32_MAX||
            !value32(element[8],reg)||!value32(element[6],rows))return false;
        if(reg<32){
            if(!rows||rows>32-reg)return false;
            inputScalars=std::max(inputScalars,(reg+rows)*4);
            if(allocateInputs){
                std::uint32_t type=0,kind=0,mode=0,cols=0,first=0;
                if(!value8(element[2],type)||!value8(element[3],kind)||!value8(element[5],mode)||
                    !value8(element[7],cols)||!value8(element[9],first)||!cols||first>=4||cols>4-first)return false;
                if(!packing.reserve(reg,first,rows,cols,type,mode,kind!=0))return false;
            }
        }
        refs.emplace(id,ref);nextId=std::max(nextId,id+1);
    }
    std::vector<std::uint32_t> projectedIds;projectedIds.reserve(projections.size());
    for(auto &p:projections){
        const auto width=p.barycentric?3u:1u;
        if(allocateInputs){
            std::uint32_t first=0;
            if(!packing.allocate(1,width,p.componentType,p.interpolation,p.reg,first))return false;
            p.mask=((1u<<width)-1)<<first;
        }
        if(p.targetName.empty()||p.reg>=32||!p.mask)return false;
        std::uint32_t first=0;while(first<4&&!(p.mask&(1u<<first)))++first;
        if(first+width>4||p.mask!=((1u<<width)-1)<<first)return false;
        inputScalars=std::max(inputScalars,(p.reg+1)*4);
        const auto fieldName="!\""+p.targetName+"\"";
        if(p.barycentric){
            const auto it=refs.find(p.inputId);Fields field;
            if(it==refs.end()||!doc.get(it->second,field)||field.size()!=11)return false;
            field[1]=fieldName;field[3]="i8 0";field[4]=doc.add({"i32 0"});
            field[8]="i32 "+std::to_string(p.reg);field[9]="i8 "+std::to_string(first);
            doc.set(it->second,field);projectedIds.push_back(p.inputId);
        }else{
            const auto id=nextId++;
            const auto idx=doc.add({"i32 0"}),used=doc.add({"i32 3","i32 1"});
            elements.push_back(doc.add({"i32 "+std::to_string(id),fieldName,"i8 "+std::to_string(p.componentType),
                "i8 0",idx,"i8 1","i32 1","i8 1","i32 "+std::to_string(p.reg),"i8 "+std::to_string(first),used}));
            projectedIds.push_back(id);
        }
    }
    doc.set(signatures[0],elements);
    if(!extendViewState(doc,inputScalars))return false;
    Fields props;if(entry[4]!="null"&&!doc.get(entry[4],props))return false;
    if(props.size()%2)return false;
    for(std::size_t i=0;i<props.size();i+=2){
        std::uint32_t tag=0;if(!value32(props[i],tag))return false;
        if(tag==0){std::uint64_t flags=0;if(!value64(props[i+1],flags))return false;
            props[i+1]="i64 "+std::to_string(flags&~(UINT64_C(1)<<22));}
    }
    if(entry[4]!="null")doc.set(entry[4],props);
    std::set<std::string> declarations;
    for(auto &line:doc.lines){
        RawCall call;
        if(!rawCall(line,call)||!begins(call.name,"@dx.op.attributeAtVertex."))continue;
        std::uint32_t id=0,row=0,col=0,vertex=0;
        if(call.args.size()!=5||!value32(call.args[1],id)||!value32(call.args[2],row)||!value8(call.args[3],col)||!value8(call.args[4],vertex))return false;
        const auto it=std::find_if(projections.begin(),projections.end(),[&](const auto &p){return !p.barycentric&&p.inputId==id&&p.row==row&&p.column==col&&p.vertex==vertex;});
        if(it==projections.end())return false;
        const auto n=std::size_t(it-projections.begin());
        call.name="@dx.op.loadInput."+call.name.substr(std::string_view("@dx.op.attributeAtVertex.").size());
        if(original.find("declare "+call.type+" "+call.name+"(")==std::string_view::npos)
            declarations.insert("declare "+call.type+" "+call.name+"(i32, i32, i32, i8, i32) nounwind readnone");
        line=rawRender(call,{"i32 4","i32 "+std::to_string(projectedIds[n]),"i32 0","i8 0","i32 undef"},call.result,true);
        if(!line.empty()&&line.back()=='\n')line.pop_back();
    }
    for(const auto &line:doc.lines){
        const auto code=rawCode(line);
        if(begins(code,"declare ")&&code.find("@dx.op.attributeAtVertex.")!=std::string_view::npos)continue;
        if(!declarations.empty()&&(begins(code,"attributes ")||begins(code,"!"))){
            for(const auto &decl:declarations)variant+=decl+"\n";declarations.clear();
        }
        variant+=line+"\n";
    }
    return declarations.empty();
}

static bool normalizeLegacyTessellationPatchSignature(ModuleText &doc,const Fields &entry,std::uint32_t domain,bool domainShader=false)
{
    if(domain<1||domain>3)return false;
    Fields signatures,elements;
    if(!doc.get(entry[2],signatures)||signatures.size()!=3)return false;
    if(signatures[2]=="null")return domainShader;
    if(!doc.get(signatures[2],elements))return false;
    struct Element {std::string ref;Fields fields;std::uint32_t id,kind,rows,cols,reg,col,semanticIndex;};
    std::vector<Element> original;
    std::array<std::vector<std::size_t>,2> tessFactors;
    for(const auto &ref:elements){
        Element e{};e.ref=ref;Fields indices;
        if(!doc.get(ref,e.fields)||e.fields.size()!=11||!value32(e.fields[0],e.id)||!value8(e.fields[3],e.kind)||
            !value32(e.fields[6],e.rows)||!value8(e.fields[7],e.cols)||!value32(e.fields[8],e.reg)||
            !value8(e.fields[9],e.col)||!doc.get(e.fields[4],indices)||indices.empty()||!value32(indices[0],e.semanticIndex))return false;
        if(e.kind==25||e.kind==26)tessFactors[e.kind-25].push_back(original.size());
        original.push_back(std::move(e));
    }
    const std::uint32_t expected[2]={domain==1?2u:domain==2?3u:4u,domain==1?0u:domain==2?1u:2u};
    std::array<std::size_t,2> leaders{SIZE_MAX,SIZE_MAX};
    for(unsigned n=0;n<2;++n){
        const auto &group=tessFactors[n];
        if(group.empty()){
            if(expected[n]&&!domainShader)return false;
            continue;
        }
        if(!expected[n])return false;
        const auto leader=std::min_element(group.begin(),group.end(),[&](auto a,auto b){return original[a].reg<original[b].reg;});
        leaders[n]=*leader;
        const auto &base=original[*leader];
        const bool reversed=domain==1&&base.semanticIndex==1;
        std::uint32_t seen=0;
        for(auto index:group){
            const auto &e=original[index];
            Fields indices;
            if(!e.rows||e.rows>expected[n]||e.cols!=1||e.col!=base.col||
                e.fields[1]!=base.fields[1]||e.fields[2]!=base.fields[2]||e.fields[5]!=base.fields[5]||
                e.fields[10]!=base.fields[10]||!doc.get(e.fields[4],indices)||indices.size()!=e.rows||
                e.reg-base.reg>expected[n]-e.rows)return false;
            for(unsigned row=0;row<e.rows;++row){
                std::uint32_t semantic=0;
                const auto offset=e.reg-base.reg+row;
                if(!value32(indices[row],semantic)||semantic!=(reversed?1u-offset:offset)||
                    (seen&(1u<<semantic)))return false;
                seen|=1u<<semantic;
            }
        }
        if(seen!=(1u<<expected[n])-1u)return false;
    }
    struct Remap {std::uint32_t id,row;bool reverse=false;std::uint32_t fourth=UINT32_MAX;};
    std::map<std::uint32_t,Remap> remap;
    Fields packed;
    for(std::size_t n=0;n<original.size();++n){
        auto &e=original[n];
        const auto group=e.kind==25||e.kind==26?e.kind-25:2u;
        if(group<2&&leaders[group]!=SIZE_MAX&&n!=leaders[group])continue;
        const auto id=static_cast<std::uint32_t>(packed.size());
        if(group<2&&leaders[group]!=SIZE_MAX){
            Fields indices;
            for(std::uint32_t row=0;row<expected[group];++row)indices.push_back("i32 "+std::to_string(row));
            e.fields[4]=doc.add(indices);e.fields[6]="i32 "+std::to_string(expected[group]);
            e.fields[8]="i32 "+std::to_string(group?expected[0]:0u);
            e.fields[9]="i8 0";
            for(auto index:tessFactors[group]){
                const auto &factor=original[index];
                const bool reverse=domain==1&&factor.rows==2&&factor.semanticIndex==1;
                if(!remap.emplace(factor.id,Remap{id,factor.semanticIndex,reverse}).second)return false;
            }
        }else if(!remap.emplace(e.id,Remap{id,0}).second)return false;
        e.fields[0]="i32 "+std::to_string(id);doc.set(e.ref,e.fields);packed.push_back(e.ref);
    }
    if(std::any_of(original.begin(),original.end(),[](const auto &e){return !e.kind;})){
        bool native16=false;
        if(!shaderNativeLowPrecision(doc,entry,native16))return false;
        if(!repackProjectedInputSignature(doc,packed,native16)){
            std::size_t fullRows=0;
            for(auto leader:leaders)if(leader!=SIZE_MAX){
                auto &factor=original[leader];
                factor.fields[9]="i8 3";
                doc.set(factor.ref,factor.fields);
                fullRows+=expected[factor.kind-25];
            }
            for(const auto &e:original)if(!e.kind&&e.cols==4)fullRows+=e.rows;
            for(auto &e:original){
                if(fullRows<=32)break;
                if(e.kind||e.cols!=4||e.rows!=1||e.col||e.fields[10]!="null")continue;
                auto tail=e.fields;
                auto &fourth=remap.at(e.id).fourth;
                fourth=static_cast<std::uint32_t>(packed.size());
                tail[0]="i32 "+std::to_string(fourth);
                tail[1]="!\"ASB_REGISTER_D\"";
                tail[7]="i8 1";tail[9]="i8 3";
                packed.push_back(doc.add(tail));
                e.fields[7]="i8 3";
                doc.set(e.ref,e.fields);
                --fullRows;
            }
            if(!repackProjectedInputSignature(doc,packed,native16))return false;
        }
    }
    doc.set(signatures[2],packed);
    unsigned serial=0;
    for(auto &line:doc.lines){
        RawCall call;
        if(!rawCall(line,call)||(!begins(call.name,"@dx.op.storePatchConstant.")&&!begins(call.name,"@dx.op.loadPatchConstant.")))continue;
        std::uint32_t id=0,row=0;if(call.args.size()<4||!value32(call.args[1],id))return false;
        const auto it=remap.find(id);if(it==remap.end())return false;
        if(!domainShader&&call.name=="@dx.op.storePatchConstant.f32"&&call.args.size()==5&&begins(call.args[4],"float 0x")){
            const auto &literal=call.args[4];
            std::uint64_t bits=0;
            const auto parsed=std::from_chars(literal.data()+8,literal.data()+literal.size(),bits,16);
            if(parsed.ec==std::errc()&&parsed.ptr==literal.data()+literal.size()&&
                (bits&0x7fffffffffffffffull)>0x7ff0000000000000ull){
                for(auto leader:leaders)if(leader!=SIZE_MAX&&remap.at(original[leader].id).id==it->second.id)
                    call.args[4]="float 0.000000e+00";
            }
        }
        call.args[1]="i32 "+std::to_string(it->second.id);
        if(it->second.fourth!=UINT32_MAX){
            std::uint32_t column=0;
            if(!value8(call.args[3],column)||column>3)return false;
            if(column==3){
                call.args[1]="i32 "+std::to_string(it->second.fourth);
                call.args[3]="i8 0";
            }
        }
        std::string prefix;
        if(it->second.row){
            const auto offset=it->second.row;
            if(value32(call.args[2],row)){
                if(it->second.reverse?row>offset:row>UINT32_MAX-offset)return false;
                call.args[2]="i32 "+std::to_string(it->second.reverse?offset-row:row+offset);
            }else{
                if(!begins(call.args[2],"i32 %"))return false;
                const auto name="%asb.patch.row."+std::to_string(serial++);
                prefix="  "+name+(it->second.reverse?" = sub i32 1, "+call.args[2].substr(4):
                    " = add "+call.args[2]+", "+std::to_string(offset))+"\n";
                call.args[2]="i32 "+name;
            }
        }
        line=prefix+rawRender(call,call.args,call.result,true);
        if(!line.empty()&&line.back()=='\n')line.pop_back();
    }
    return true;
}

static bool materializeLegacyHullControlPoints(ModuleText &doc,Fields entry,const Fields &state)
{
    Fields entries,signature,inputs,outputs;
    std::uint32_t inCount=0,outCount=0;
    if(!doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entry[2],signature)||signature.size()!=3||
        !value32(state[1],inCount)||!value32(state[2],outCount)||inCount>32||(outCount&&inCount!=outCount)||
        (signature[1]!="null"&&!doc.get(signature[1],outputs))||(!outCount&&!outputs.empty())||
        (!outputs.empty()&&!doc.get(signature[0],inputs)))return false;
    std::string body="define void @asb.hull.main() {\n";
    const auto declare=[&](const std::string &name,const std::string &args){
        const auto prefix="declare "+name+"(";
        if(std::none_of(doc.lines.begin(),doc.lines.end(),[&](const auto &line){return begins(line,prefix);}))
            doc.lines.push_back(prefix+args);
    };
    if(!outputs.empty()){
        declare("i32 @dx.op.outputControlPointID.i32","i32) nounwind readnone");
        body+="  %cp = call i32 @dx.op.outputControlPointID.i32(i32 107)\n";
    }
    unsigned serial=0;
    for(const auto &ref:outputs){
        Fields output,input;
        std::uint32_t component=0,rows=0,cols=0;
        if(!doc.get(ref,output)||output.size()!=11||!value8(output[2],component)||
            !value32(output[6],rows)||!rows||rows>32||!value8(output[7],cols)||!cols||cols>4)return false;
        if(std::none_of(inputs.begin(),inputs.end(),[&](const auto &source){
            return doc.get(source,input)&&input.size()==11&&input[2]==output[2]&&
                std::equal(input.begin()+6,input.begin()+10,output.begin()+6);
        }))return false;
        std::string type,suffix;
        switch(component){
        case 2:case 3:type=suffix="i16";break;
        case 4:case 5:type=suffix="i32";break;
        case 8:type="half";suffix="f16";break;
        case 9:type="float";suffix="f32";break;
        default:return false;
        }
        declare(type+" @dx.op.loadInput."+suffix,"i32, i32, i32, i8, i32) nounwind readonly");
        declare("void @dx.op.storeOutput."+suffix,"i32, i32, i32, i8, "+type+") nounwind");
        for(unsigned r=0;r<rows;++r)for(unsigned c=0;c<cols;++c){
            const auto value="%cp."+std::to_string(serial++);
            const auto index=", i32 "+std::to_string(r)+", i8 "+std::to_string(c)+", ";
            body+="  "+value+" = call "+type+" @dx.op.loadInput."+suffix+"(i32 4, "+input[0]+index+"i32 %cp)\n";
            body+="  call void @dx.op.storeOutput."+suffix+"(i32 5, "+output[0]+index+type+" "+value+")\n";
        }
    }
    doc.lines.push_back(body+"  ret void\n}");
    entry[0]="void ()* @asb.hull.main";entry[1]="!\"asb.hull.main\"";
    doc.set(entries[0],entry);
    return true;
}

static bool normalizeLegacyTessellationStage(ModuleText &doc,const Fields &entry,ShaderStage stage)
{
    Fields props,state;std::uint32_t domain=0;
    const bool ds=stage==ShaderStage::Domain;
    if(!doc.get(entry[4],props)||props.size()%2)return false;
    for(std::size_t i=0;i<props.size();i+=2){
        std::uint32_t tag=0;if(!value32(props[i],tag))return false;
        if(tag!=(ds?2u:3u))continue;
        if(domain||!doc.get(props[i+1],state)||state.size()!=(ds?2u:7u)||!value32(state[ds?0:3],domain))return false;
        if(!ds){
            if(entry[0]=="null"&&!materializeLegacyHullControlPoints(doc,entry,state))return false;
            if(state[4]=="i32 2")state[4]="i32 1";
            if(state[6]=="float 0.000000e+00")state[6]="float 6.400000e+01";
            doc.set(props[i+1],state);
        }
    }
    return normalizeLegacyTessellationPatchSignature(doc,entry,domain,ds);
}

bool projectDomainInputRowsModule(std::string_view original,std::string &variant)
{
    variant.clear();
    ModuleText doc(original);Fields models,model,entries,entry,signature,inputs;
    if(!doc.get("!dx.shaderModel",models)||models.size()!=1||!doc.get(models[0],model)||model.size()!=3||
        model[0]!="!\"ds\""||!doc.get("!dx.entryPoints",entries)||entries.size()!=1||
        !doc.get(entries[0],entry)||entry.size()!=5||entry[2]=="null"||!doc.get(entry[2],signature)||signature.size()!=3||
        signature[0]=="null"||!doc.get(signature[0],inputs))return false;
    struct Input {std::string reference;std::uint32_t rows,columns;};
    std::map<std::uint32_t,Input> elements;
    for(const auto &ref:inputs){
        Fields row;std::uint32_t id=0,rows=0,columns=0;
        if(!doc.get(ref,row)||row.size()!=11||!value32(row[0],id)||!value32(row[6],rows)||!rows||rows>32||
            !value8(row[7],columns)||!columns||columns>4||!elements.emplace(id,Input{ref,rows,columns}).second)return false;
    }
    std::string prefix="asb.domain.input.";
    while(original.find(prefix)!=std::string_view::npos)prefix+='x';
    std::set<std::uint32_t> projected;
    unsigned serial=0;
    for(auto &line:doc.lines){
        RawCall call;
        if(!rawCall(line,call)||!begins(call.name,"@dx.op.loadInput."))continue;
        std::uint32_t opcode=0,id=0,row=0,column=0;
        if(call.args.size()!=5||call.result.empty()||!value32(call.args[0],opcode)||opcode!=4||
            !value32(call.args[1],id)||!value8(call.args[3],column))return false;
        if(value32(call.args[2],row))continue;
        const auto it=elements.find(id);
        if(it==elements.end()||column>=it->second.columns||!begins(call.args[2],"i32 %")||
            (call.type!="float"&&call.type!="half"&&call.type!="i32"&&call.type!="i16"&&call.type!="i64"&&call.type!="double"))return false;
        const auto stem="%"+prefix+std::to_string(serial++)+".";
        const auto dynamic=call.args[2].substr(4);
        auto args=call.args;
        args[2]="i32 0";
        std::string previous=it->second.rows==1?call.result:stem+"value.0";
        std::string replacement=rawRender(call,args,previous,true);
        for(std::uint32_t r=1;r<it->second.rows;++r){
            const auto suffix=std::to_string(r),value=stem+"value."+suffix,condition=stem+"row."+suffix;
            args[2]="i32 "+suffix;
            replacement+=rawRender(call,args,value,true);
            replacement+="  "+condition+" = icmp eq i32 "+dynamic+", "+suffix+"\n";
            const auto selected=r+1==it->second.rows?call.result:stem+"selected."+suffix;
            replacement+="  "+selected+" = select i1 "+condition+", "+call.type+" "+value+", "+call.type+" "+previous+"\n";
            previous=selected;
        }
        projected.insert(id);line=std::move(replacement);
    }
    if(projected.empty())return false;
    for(auto id:projected){
        const auto &input=elements.at(id);
        Fields row,properties,retained;
        if(!doc.get(input.reference,row)||row.size()!=11)return false;
        if(row[10]=="null")continue;
        if(!doc.get(row[10],properties)||properties.size()%2)return false;
        for(std::size_t i=0;i<properties.size();i+=2){
            std::uint32_t tag=0;if(!value32(properties[i],tag))return false;
            if(tag!=2){retained.push_back(properties[i]);retained.push_back(properties[i+1]);}
        }
        row[10]=retained.empty()?"null":doc.add(retained);
        doc.set(input.reference,row);
    }
    for(const auto &line:doc.lines)variant+=line+"\n";
    return true;
}

bool projectMeshOutputRowsModule(std::string_view original,std::string &variant,bool &required)
{
    variant.clear();required=false;
    ModuleText doc(original);
    struct Store {std::size_t line;RawCall call;std::uint32_t kind;};
    std::vector<Store> stores;
    for(std::size_t i=0;i<doc.lines.size();++i){
        RawCall call;
        if(!rawCall(doc.lines[i],call))continue;
        const auto kind=begins(call.name,"@dx.op.storeVertexOutput.")?1u:
            begins(call.name,"@dx.op.storePrimitiveOutput.")?2u:0u;
        if(!kind)continue;
        if(call.args.size()!=6){required=true;return false;}
        std::uint32_t row=0;
        if(value32(call.args[2],row))continue;
        required=true;stores.push_back({i,std::move(call),kind});
    }
    if(stores.empty())return false;
    Fields models,model,entries,entry,signature;
    if(!doc.get("!dx.shaderModel",models)||models.size()!=1||!doc.get(models[0],model)||model.size()!=3||
        model[0]!="!\"ms\""||!doc.get("!dx.entryPoints",entries)||entries.size()!=1||
        !doc.get(entries[0],entry)||entry.size()!=5||entry[2]=="null"||
        !doc.get(entry[2],signature)||signature.size()!=3)return false;
    struct Element {std::string reference;std::uint32_t rows,columns;};
    std::map<std::pair<std::uint32_t,std::uint32_t>,Element> elements;
    for(std::uint32_t kind=1;kind<=2;++kind){
        if(signature[kind]=="null")continue;
        Fields fields;if(!doc.get(signature[kind],fields))return false;
        for(const auto &ref:fields){
            Fields row;std::uint32_t id=0,rows=0,columns=0;
            if(!doc.get(ref,row)||row.size()!=11||!value32(row[0],id)||!value32(row[6],rows)||!rows||rows>32||
                !value8(row[7],columns)||!columns||columns>4||
                !elements.emplace(std::make_pair(kind,id),Element{ref,rows,columns}).second)return false;
        }
    }
    std::string prefix="@asb.mesh.output.";
    while(original.find(prefix)!=std::string_view::npos)prefix+='x';
    std::map<std::tuple<std::string,std::uint32_t,std::uint32_t,std::string>,std::string> helpers;
    std::set<std::pair<std::uint32_t,std::uint32_t>> projected;
    std::string definitions;
    for(const auto &store:stores){
        const auto &call=store.call;
        std::uint32_t opcode=0,id=0,column=0;
        if(call.type!="void"||!call.result.empty()||!value32(call.args[0],opcode)||opcode!=170+store.kind||
            !value32(call.args[1],id)||!value8(call.args[3],column)||!begins(call.args[2],"i32 %")||
            !begins(call.args[5],"i32 "))return false;
        const auto item=elements.find({store.kind,id});
        if(item==elements.end()||column>=item->second.columns)return false;
        const auto split=call.args[4].find(' ');
        if(split==std::string::npos)return false;
        const auto type=call.args[4].substr(0,split);
        if(type!="float"&&type!="half"&&type!="i32"&&type!="i16"&&type!="i64"&&type!="double")return false;
        const auto key=std::make_tuple(call.name,id,column,type);
        auto found=helpers.find(key);
        if(found==helpers.end()){
            const auto name=prefix+std::to_string(helpers.size());
            found=helpers.emplace(key,name).first;
            definitions+="define internal void "+name+"(i32 %row, "+type+" %value, i32 %element) alwaysinline {\n"
                "entry:\n  switch i32 %row, label %done [\n";
            for(std::uint32_t row=0;row<item->second.rows;++row)
                definitions+="    i32 "+std::to_string(row)+", label %row."+std::to_string(row)+"\n";
            definitions+="  ]\n";
            for(std::uint32_t row=0;row<item->second.rows;++row){
                auto args=call.args;args[2]="i32 "+std::to_string(row);args[4]=type+" %value";args[5]="i32 %element";
                definitions+="row."+std::to_string(row)+":\n"+rawRender(call,args,{},false)+"  br label %done\n";
            }
            definitions+="done:\n  ret void\n}\n";
        }
        auto projectedCall=call;projectedCall.name=found->second;
        doc.lines[store.line]=rawRender(projectedCall,{call.args[2],call.args[4],call.args[5]},{},true);
        projected.emplace(store.kind,id);
    }
    for(const auto &key:projected){
        const auto &element=elements.at(key);
        Fields row,properties,retained;
        if(!doc.get(element.reference,row)||row.size()!=11)return false;
        if(row[10]=="null")continue;
        if(!doc.get(row[10],properties)||properties.size()%2)return false;
        for(std::size_t i=0;i<properties.size();i+=2){
            std::uint32_t tag=0;if(!value32(properties[i],tag))return false;
            if(tag!=2){retained.push_back(properties[i]);retained.push_back(properties[i+1]);}
        }
        row[10]=retained.empty()?"null":doc.add(retained);
        doc.set(element.reference,row);
    }
    bool inserted=false;
    for(const auto &line:doc.lines){
        if(!inserted&&(begins(trim(line),"attributes #")||begins(trim(line),"!"))){
            variant+=definitions;inserted=true;
        }
        variant+=line+"\n";
    }
    if(!inserted)variant+=definitions;
    return true;
}

bool projectGeometryPatchInputModule(std::string_view original,std::uint32_t endpointField,std::string &variant)
{
    variant.clear();
    ModuleText doc(original);Fields models,model,entries,entry,props;
    if(!doc.get("!dx.shaderModel",models)||models.size()!=1||!doc.get(models[0],model)||model.size()!=3||model[0]!="!\"gs\""||
        !doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entries[0],entry)||entry.size()!=5||
        !doc.get(entry[4],props)||props.size()%2)return false;
    for(std::size_t i=0;i<props.size();i+=2){
        std::uint32_t tag=0;if(!value32(props[i],tag))return false;
        if(tag!=1)continue;
        Fields geometry;std::uint32_t primitive=0;
        constexpr std::uint32_t firstPatch=8;
        if(!doc.get(props[i+1],geometry)||geometry.size()!=5||!value32(geometry[0],primitive)||primitive<firstPatch)
            return false;
        const auto width=primitive-firstPatch+1;
        if(!endpointField){
            if(width>=geometryPatchInputPrimitives.size()||!geometryPatchInputPrimitives[width])return false;
            geometry[0]="i32 "+std::to_string(geometryPatchInputPrimitives[width]);
        }else{
            Fields signatures,inputs;
            if(width>32||!doc.get(entry[2],signatures)||signatures.size()!=3||!doc.get(signatures[0],inputs)||
                endpointField>inputs.size())return false;
            const auto rows=(width+1)/2,endpoint=endpointField-1;
            if(inputs.size()>32/rows)return false;
            std::vector<Fields> fields(inputs.size());
            std::vector<std::uint32_t> columns(inputs.size()),dynamic(inputs.size());
            for(unsigned j=0;j<inputs.size();++j){
                auto &field=fields[j];std::uint32_t id=0,count=0,start=0,column=0;
                if(!doc.get(inputs[j],field)||field.size()!=11||!value32(field[0],id)||id!=j||
                    !value32(field[6],count)||count!=1||!value8(field[7],columns[j])||!columns[j]||
                    columns[j]+(j==endpoint)>4||!value32(field[8],start)||start!=j||!value8(field[9],column)||column)return false;
            }
            std::uint32_t tagType=0;
            if(!value8(fields[endpoint][2],tagType)||(tagType!=4&&tagType!=5&&tagType!=9))return false;
            const bool floating=tagType==9;
            const std::string tagFunction=floating?"float @dx.op.loadInput.f32":"i32 @dx.op.loadInput.i32";
            if(original.find(tagFunction+"(")==std::string_view::npos)
                doc.lines.push_back("declare "+tagFunction+"(i32, i32, i32, i8, i32) nounwind readnone");
            const auto tagLoad=tagFunction+
                "(i32 4, i32 "+std::to_string(endpoint)+", i32 0, i8 "+std::to_string(columns[endpoint])+", i32 0)";
            for(std::size_t line=0;line<doc.lines.size();++line){
                RawCall call;
                if(!rawCall(doc.lines[line],call)||!begins(call.name,"@dx.op.loadInput."))continue;
                std::uint32_t id=0,column=0,cp=0;
                if(call.args.size()!=5||!value32(call.args[1],id)||id>=inputs.size()||call.args[2]!="i32 0"||
                    !value8(call.args[3],column)||column>=columns[id]||!begins(call.args[4],"i32 "))return false;
                const auto stem="%asb.patch."+std::to_string(line);
                std::string code="  "+stem+".tag = call "+tagLoad+"\n";
                if(floating)code+="  "+stem+".first = fptoui float "+stem+".tag to i32\n";
                std::string side;
                if(value32(call.args[4],cp)){
                    if(cp>=width)return false;
                    call.args[2]="i32 "+std::to_string(cp/2);
                    side=std::to_string(cp&1u);
                }else{
                    dynamic[id]|=1u<<column;
                    code+="  "+stem+".row = lshr "+call.args[4]+", 1\n  "+stem+".side = and "+call.args[4]+", 1\n";
                    call.args[2]="i32 "+stem+".row";side=stem+".side";
                }
                code+="  "+stem+".axis = xor i32 "+stem+(floating?".first, ":".tag, ")+side+"\n";
                call.args[4]="i32 "+stem+".axis";
                doc.lines[line]=code+rawRender(call,call.args,call.result,true);
            }
            for(unsigned j=0;j<inputs.size();++j){
                auto &field=fields[j];Fields indices;
                for(unsigned r=0;r<rows;++r)indices.push_back("i32 "+std::to_string(j*rows+r));
                field[1]="!\"ASB_PATCH\"";field[4]=doc.add(indices);field[6]="i32 "+std::to_string(rows);
                field[7]="i8 "+std::to_string(columns[j]+(j==endpoint));field[8]=indices.front();
                field[10]=dynamic[j]?doc.add({"i32 2","i32 "+std::to_string(dynamic[j])}):"null";
                inputs[j]=doc.add(field);
            }
            signatures[0]=doc.add(inputs);doc.set(entry[2],signatures);
            for(auto &line:doc.lines)if(begins(trim(line),"!dx.viewIdState = "))line.clear();
            geometry[0]="i32 2";
        }
        doc.set(props[i+1],geometry);
        if(original.find("!\"dxbc2dxil ")!=std::string_view::npos&&!normalizeLegacyModule(doc))return false;
        for(const auto &line:doc.lines)variant+=line+"\n";
        return true;
    }
    return false;
}

bool projectIsolineModule(std::string_view original,ShaderStage stage,std::uint32_t partition,
    std::string &variant,std::uint32_t &flags)
{
    variant.clear();
    const bool hull=stage==ShaderStage::Hull;
    ModuleText doc(original);Fields entries,entry,props,signatures,fields;
    if((!hull&&stage!=ShaderStage::Domain)||!doc.get("!dx.entryPoints",entries)||entries.size()!=1||
        !doc.get(entries[0],entry)||entry.size()!=5||!doc.get(entry[4],props)||props.size()%2||
        !doc.get(entry[2],signatures)||signatures.size()!=3||!doc.get(signatures[2],fields))return false;
    std::string stateId;Fields state;
    for(std::size_t i=0;i<props.size();i+=2){
        std::uint32_t tag=0,domain=0;
        if(!value32(props[i],tag))return false;
        if(tag!=(hull?3u:2u))continue;
        if(!stateId.empty()||!doc.get(props[i+1],state)||state.size()!=(hull?7u:2u)||
            !value32(state[hull?3:0],domain)||domain!=1)return false;
        stateId=props[i+1];
    }
    std::uint32_t constantDetail=!hull&&partition>4?partition>>1:0;
    if(constantDetail)partition=(partition&1u)?3u:4u;
    if(stateId.empty()||(hull&&!value32(state[4],partition))||!partition||partition>4)return false;
    const bool fractional=partition>=3,odd=partition==3;
    if(hull){
        flags=partition;
        if(!fractional)return true;
        if(entry[0]=="null"&&!materializeLegacyHullControlPoints(doc,entry,state))return false;
        state[4]="i32 1";
        doc.set(stateId,state);
    }
    std::uint32_t factors=UINT32_MAX,next=0,reg=0;
    for(const auto &ref:fields){
        Fields row;std::uint32_t id=0,kind=0,rows=0,start=0;
        if(!doc.get(ref,row)||row.size()!=11||!value32(row[0],id)||id>=128||!value8(row[3],kind)||
            !value32(row[6],rows)||!value32(row[8],start)||start>=32||rows>32-start||
            row[1]=="!\"ASB_ISOLINE_DETAIL\"")return false;
        if(kind==25){
            if(factors!=UINT32_MAX||rows!=2||row[2]!="i8 9"||row[7]!="i8 1")return false;
            factors=id;
        }
        reg=std::max(reg,start+rows);next=std::max(next,id+1);
    }
    if(factors==UINT32_MAX)return false;
    if(fractional&&hull&&(reg>=32||next>=128)){
        for(const auto &line:doc.lines){
            RawCall call;
            if(!rawCall(line,call)||call.name!="@dx.op.storePatchConstant.f32")continue;
            std::uint32_t id=0,row=0;
            if(call.args.size()!=5||!value32(call.args[1],id))return false;
            if(id!=factors)continue;
            if(!value32(call.args[2],row))return false;
            if(row)continue;
            std::uint64_t bits=0;
            if(!begins(call.args[4],"float ")||!rawFloatingBits(std::string_view(call.args[4]).substr(6),bits))return false;
            double value=0;
            std::memcpy(&value,&bits,sizeof(value));
            const auto detail=static_cast<float>(value);
            std::uint32_t literal=0;
            std::memcpy(&literal,&detail,sizeof(literal));
            if(literal<0x00800000u||literal>=0x7f800000u||(constantDetail&&constantDetail!=literal))return false;
            constantDetail=literal;
        }
        if(!constantDetail)return false;
        flags=(constantDetail<<1)|(partition&1u);
    }
    if(fractional&&!constantDetail){
        if(reg>=32||next>=128)return false;
        fields.push_back(doc.add({"i32 "+std::to_string(next),"!\"ASB_ISOLINE_DETAIL\"","i8 9","i8 0",
            doc.add({"i32 0"}),"i8 0","i32 1","i8 1","i32 "+std::to_string(reg),"i8 0","null"}));
        signatures[2]=doc.add(fields);doc.set(entry[2],signatures);
    }
    std::string prefix="%asb.iso.";
    while(original.find(prefix)!=std::string_view::npos)prefix+='x';
    unsigned serial=0;
    bool changed=false,declared=false,integerUnary=false;
    std::string code;
    const auto emit=[&](const std::string &expression){
        const auto id=prefix+std::to_string(serial++);
        code+="  "+id+" = "+expression+"\n";return id;
    };
    const auto unary=[&](unsigned op,const std::string &operand){
        return emit("call float @dx.op.unary.f32(i32 "+std::to_string(op)+", float "+operand+")");
    };
    const auto load=[&](unsigned id,unsigned row){
        return emit("call float @dx.op.loadPatchConstant.f32(i32 104, i32 "+std::to_string(id)+
            ", i32 "+std::to_string(row)+", i8 0)");
    };
    const auto clamp=[&](const std::string &value,bool detail){
        const auto low=emit("call float @dx.op.binary.f32(i32 35, float "+value+
            (detail&&!odd?", float 2.000000e+00)":", float 1.000000e+00)"));
        return emit("call float @dx.op.binary.f32(i32 36, float "+low+
            (detail&&odd?", float 6.300000e+01)":", float 6.400000e+01)"));
    };
    const auto location=[&](const std::string &coord,unsigned axis){
        const auto count=unary(28,clamp(load(factors,axis),false));
        const auto segments=emit("fptoui float "+count+" to i32");
        const auto index=emit("fptoui float "+unary(26,emit("fmul float "+coord+", "+count))+" to i32");
        const auto back=emit("sub i32 "+segments+", "+index);
        const auto flip=emit("icmp ugt i32 "+index+", "+back);
        const auto half=emit("select i1 "+flip+", i32 "+back+", i32 "+index);
        const auto step=[&](const std::string &n){
            const auto bias=emit("lshr i32 "+n+", 1");
            const auto numerator=emit("add i32 "+bias+", 65536");
            return emit("udiv i32 "+numerator+", "+n);
        };
        auto fixed=emit("mul i32 "+half+", "+step(segments));
        if(fractional&&!axis){
            const auto originalDetail=clamp(constantDetail?
                emit("bitcast i32 "+std::to_string(constantDetail)+" to float"):load(next,0),true);
            const auto scaled=emit("fmul float "+originalDetail+", 6.553600e+04");
            const auto detail=emit("fptoui float "+unary(26,scaled)+" to i32");
            const auto rounded=emit("add i32 "+detail+(odd?", 65537":", 1"));
            const auto halfFactor=emit("lshr i32 "+rounded+", 1");
            const auto weight=emit("and i32 "+halfFactor+", 65535");
            const auto whole=emit("lshr i32 "+halfFactor+", 16");
            const auto floorCount=emit("shl i32 "+whole+", 1");
            const auto floorSegments=odd?emit("sub i32 "+floorCount+", 1"):floorCount;
            const auto base=odd?emit("sub i32 "+whole+", 1"):whole;
            const auto zero=emit("icmp eq i32 "+base+", 0");
            const auto safe=emit("select i1 "+zero+", i32 1, i32 "+base);
            integerUnary=true;
            const auto leading=emit("call i32 @dx.op.unaryBits.i32(i32 33, i32 "+safe+")");
            const auto msb=emit("lshr i32 -2147483648, "+leading);
            const auto tail=emit("xor i32 "+safe+", "+msb);
            const auto twice=emit("shl i32 "+tail+", 1");
            const auto split=emit("or i32 "+twice+", 1");
            const auto threshold=odd?emit("select i1 "+zero+", i32 0, i32 "+split):split;
            const auto after=emit("icmp ugt i32 "+half+", "+threshold);
            const auto earlier=emit("and i1 "+after+", "+emit("icmp ne i32 "+weight+", 0"));
            const auto floorIndex=emit("add i32 "+half+", "+emit("sext i1 "+earlier+" to i32"));
            const auto lower=emit("mul i32 "+floorIndex+", "+step(floorSegments));
            const auto difference=emit("sub i32 "+fixed+", "+lower);
            const auto blend=emit("mul i32 "+difference+", "+weight);
            const auto delta=emit("ashr i32 "+emit("add i32 "+blend+", 32768")+", 16");
            fixed=emit("add i32 "+lower+", "+delta);
        }
        const auto middle=emit("icmp eq i32 "+index+", "+back);
        const auto mirror=emit("sub i32 65536, "+fixed);
        const auto position=emit("select i1 "+flip+", i32 "+mirror+", i32 "+fixed);
        const auto value=emit("select i1 "+middle+", i32 32768, i32 "+position);
        return emit("uitofp i32 "+value+" to float");
    };
    for(const auto &line:doc.lines){
        const auto text=rawCode(line);
        if(begins(text,"!dx.viewIdState ="))continue;
        if(!declared&&(begins(text,"attributes ")||begins(text,"!"))){
            const bool coordinates=hull||serial!=0;
            if(coordinates&&original.find("@dx.op.unary.f32(")==std::string_view::npos)
                variant+="declare float @dx.op.unary.f32(i32, float) nounwind readnone\n";
            if(integerUnary&&original.find("@dx.op.unaryBits.i32(")==std::string_view::npos)
                variant+="declare i32 @dx.op.unaryBits.i32(i32, i32) nounwind readnone\n";
            if(coordinates&&original.find("@dx.op.binary.f32(")==std::string_view::npos)
                variant+="declare float @dx.op.binary.f32(i32, float, float) nounwind readnone\n";
            if(!hull&&original.find("@dx.op.loadPatchConstant.f32(")==std::string_view::npos)
                variant+="declare float @dx.op.loadPatchConstant.f32(i32, i32, i32, i8) nounwind readnone\n";
            declared=true;
        }
        RawCall call;
        if(!rawCall(line,call)){variant+=line+"\n";continue;}
        code.clear();
        if(!hull&&call.name=="@dx.op.domainLocation.f32"){
            std::uint32_t axis=0;
            if(call.args.size()!=2||!value8(call.args[1],axis)||axis>1||call.result.empty())return false;
            const auto input=prefix+std::to_string(serial++);
            code+=rawRender(call,call.args,input,true);
            const auto value=location(input,axis);
            variant+=code+"  "+call.result+" = fmul float "+value+", 0x3EF0000000000000\n";
            changed=true;continue;
        }
        std::uint32_t id=0,row=0;
        if(fractional&&call.name==(hull?"@dx.op.storePatchConstant.f32":"@dx.op.loadPatchConstant.f32")&&
            call.args.size()==(hull?5u:4u)&&value32(call.args[1],id)&&id==factors){
            if(!value32(call.args[2],row))return false;
            if(!row){
                if(!constantDetail){
                    call.args[1]="i32 "+std::to_string(next);call.args[2]="i32 0";
                    variant+=rawRender(call,call.args,call.result,true);
                }else if(!hull){
                    variant+="  "+call.result+" = bitcast i32 "+std::to_string(constantDetail)+" to float\n";
                }
                if(hull){
                    if(!begins(call.args[4],"float "))return false;
                    const auto originalValue=call.args[4].substr(6);
                    const auto positive=emit("fcmp ogt float "+originalValue+", 0.000000e+00");
                    const auto scaled=emit("fmul float "+clamp(originalValue,true)+", 6.553600e+04");
                    const auto detail=emit("fptoui float "+unary(26,scaled)+" to i32");
                    const auto rounded=emit("add i32 "+detail+(odd?", 196607":", 131071"));
                    const auto whole=emit("lshr i32 "+rounded+", 17");
                    const auto twice=emit("shl i32 "+whole+", 1");
                    const auto segments=odd?emit("sub i32 "+twice+", 1"):twice;
                    const auto count=emit("uitofp i32 "+segments+" to float");
                    const auto value=emit("select i1 "+positive+", float "+count+", float 0.000000e+00");
                    call.args[1]="i32 "+std::to_string(id);call.args[4]="float "+value;
                    variant+=code+rawRender(call,call.args,call.result,true);
                }
                changed=true;continue;
            }
        }
        variant+=line+"\n";
    }
    return declared&&changed;
}

bool projectTessellationPointsModule(std::string_view original,ShaderStage stage,std::uint32_t domain,
    std::uint32_t capturedRows,std::string &variant)
{
    variant.clear();
    const bool hull=stage==ShaderStage::Hull;
    if((!hull&&stage!=ShaderStage::Domain)||domain<1||domain>3||capturedRows>32)return false;
    std::string pruned;
    std::uint32_t removed=0;
    if(!hull&&capturedRows&&capturedRows<32&&pruneShaderOutputModule(original,false,0,pruned,removed,nullptr,stage,capturedRows))
        original=pruned;
    ModuleText doc(original);Fields entries,entry,props;
    if(!doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entries[0],entry)||entry.size()!=5||
        !doc.get(entry[4],props)||props.size()%2)return false;
    const bool legacy=original.find("!\"dxbc2dxil ")!=std::string_view::npos;
    bool found=false;
    for(std::size_t i=0;i<props.size();i+=2){
        std::uint32_t tag=0;if(!value32(props[i],tag))return false;
        if(tag!=(hull?3u:2u))continue;
        Fields state;std::uint32_t kind=0;
        if(found||!doc.get(props[i+1],state)||state.size()!=(hull?7u:2u)||
            !value32(state[hull?3:0],kind)||kind!=domain)return false;
        if(hull){
            if(state[5]!="i32 1")return false;
            state[5]=domain==1?"i32 2":"i32 3";
            doc.set(props[i+1],state);
        }
        found=true;
    }
    if(!found||(legacy&&!normalizeLegacyTessellationStage(doc,entry,stage)))return false;
    std::uint32_t output=0;
    if(!hull&&!appendStreamLink(doc,entry,true,output,true))return false;
    if(legacy&&!normalizeLegacyModule(doc))return false;
    if(hull){
        for(const auto &line:doc.lines)variant+=line+"\n";
        return true;
    }
    const auto at=entry[0].find('@');
    if(at==std::string::npos)return false;
    const auto symbol=entry[0].substr(at)+"(";
    std::string prefix="asb.tess.coord.";
    while(original.find(prefix)!=std::string_view::npos)prefix+='x';
    bool inEntry=false,declared=false;
    std::size_t serial=0;
    for(const auto &line:doc.lines){
        const auto text=rawCode(line);
        if(begins(text,"!dx.viewIdState ="))continue;
        if(begins(text,"define "))inEntry=text.find(symbol)!=std::string_view::npos;
        if(text=="}")inEntry=false;
        if(inEntry&&text=="ret void")for(unsigned i=0;i<2;++i){
            const auto value="%"+prefix+std::to_string(serial++),col=std::to_string(i);
            variant+="  "+value+" = call float @dx.op.domainLocation.f32(i32 105, i8 "+col+")\n"
                "  call void @dx.op.storeOutput.f32(i32 5, i32 "+std::to_string(output)+", i32 0, i8 "+col+", float "+value+")\n";
        }
        if(!declared&&(begins(text,"attributes ")||begins(text,"!"))){
            if(original.find("@dx.op.domainLocation.f32(")==std::string_view::npos)
                variant+="declare float @dx.op.domainLocation.f32(i32, i8) nounwind readnone\n";
            if(original.find("@dx.op.storeOutput.f32(")==std::string_view::npos)
                variant+="declare void @dx.op.storeOutput.f32(i32, i32, i32, i8, float) nounwind\n";
            declared=true;
        }
        variant+=line+"\n";
    }
    return serial&&declared;
}

bool projectHullInputCountModule(std::string_view original,std::uint32_t count,std::string &variant)
{
    variant.clear();if(!count||count>32)return false;
    ModuleText doc(original);Fields models,model,entries,entry,props;
    if(!doc.get("!dx.shaderModel",models)||models.size()!=1||!doc.get(models[0],model)||model.size()!=3||model[0]!="!\"hs\""||
        !doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entries[0],entry)||entry.size()!=5||
        !doc.get(entry[4],props)||props.size()%2)return false;
    const bool legacy=original.find("!\"dxbc2dxil ")!=std::string_view::npos;
    bool projected=false;
    for(std::size_t i=0;i<props.size();i+=2){
        std::uint32_t tag=0;if(!value32(props[i],tag))return false;
        if(tag!=3)continue;
        Fields hull;std::uint32_t prior=0;
        if(projected||!doc.get(props[i+1],hull)||hull.size()!=7||!value32(hull[1],prior)||
            !prior||prior>32||prior==count)return false;
        hull[1]="i32 "+std::to_string(count);
        if(legacy){
            std::uint32_t domain=0;
            if(!value32(hull[3],domain)||!normalizeLegacyTessellationPatchSignature(doc,entry,domain))return false;
            if(hull[6]=="float 0.000000e+00")hull[6]="float 6.400000e+01";
        }
        doc.set(props[i+1],hull);projected=true;
    }
    if(!projected)return false;
    if(legacy&&!normalizeLegacyModule(doc))return false;
    for(const auto &line:doc.lines)variant+=line+"\n";
    return true;
}

bool projectMeshCullDistanceModule(std::string_view original,ShaderStage stage,std::string_view semantic,std::string &variant)
{
    variant.clear();
    if(semantic.empty()||(stage!=ShaderStage::Mesh&&stage!=ShaderStage::Fragment))return false;
    ModuleText doc(original);Fields models,model,entries,entry,signatures,elements;
    const bool mesh=stage==ShaderStage::Mesh;
    if(!doc.get("!dx.shaderModel",models)||models.size()!=1||!doc.get(models[0],model)||model.size()!=3||
        model[0]!="!\""+std::string(mesh?"ms":"ps")+"\""||
        !doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entries[0],entry)||entry.size()!=5||
        entry[2]=="null"||!doc.get(entry[2],signatures)||signatures.size()!=3||
        signatures[mesh?1:0]=="null"||!doc.get(signatures[mesh?1:0],elements))return false;
    struct Plane {std::uint32_t base,rows,cols;};
    std::map<std::uint32_t,Plane> planes;
    std::uint32_t components=0;
    for(auto &ref:elements){
        Fields row;std::uint32_t id=0,kind=0,format=0,rows=0,cols=0;
        if(!doc.get(ref,row)||row.size()!=11||!value8(row[3],kind))return false;
        if(kind!=7)continue;
        if(!value32(row[0],id)||!value8(row[2],format)||format!=9||
            !value32(row[6],rows)||!rows||rows>8||!value8(row[7],cols)||!cols||cols>4||
            rows*cols>8-components||!planes.emplace(id,Plane{components,rows,cols}).second)return false;
        components+=rows*cols;
        row[1]="!\""+std::string(semantic)+"\"";row[3]="i8 0";
        ref=doc.add(row);
    }
    if(!components)return false;
    bool native16=false;
    if(!shaderNativeLowPrecision(doc,entry,native16)||!repackProjectedInputSignature(doc,elements,native16))return false;
    doc.set(signatures[mesh?1:0],elements);
    if(!mesh){
        for(const auto &line:doc.lines)variant+=line+"\n";
        return true;
    }
    Fields properties,meshState,threads,primitives;
    if(entry[4]=="null"||!doc.get(entry[4],properties)||properties.size()%2)return false;
    std::uint32_t vertices=0,maximumPrimitives=0,topology=0,groupSize=0;
    bool foundMesh=false;
    for(std::size_t i=0;i<properties.size();i+=2){
        std::uint32_t tag=0;if(!value32(properties[i],tag))return false;
        if(tag!=9)continue;
        if(foundMesh||!doc.get(properties[i+1],meshState)||meshState.size()!=5||
            !doc.get(meshState[0],threads)||threads.size()!=3||
            !value32(meshState[1],vertices)||!vertices||vertices>256||
            !value32(meshState[2],maximumPrimitives)||!maximumPrimitives||maximumPrimitives>256||
            !value32(meshState[3],topology)||(topology!=1&&topology!=2))return false;
        groupSize=1;
        for(const auto &t:threads){
            std::uint32_t size=0;if(!value32(t,size)||!size||size>128/groupSize)return false;
            groupSize*=size;
        }
        foundMesh=true;
    }
    if(!foundMesh)return false;
    const auto primitiveVertices=topology+1;
    if(signatures[2]!="null"&&!doc.get(signatures[2],primitives))return false;
    std::uint32_t cullId=UINT32_MAX,nextId=0;
    for(const auto &ref:primitives){
        Fields row;std::uint32_t id=0,kind=0;
        if(!doc.get(ref,row)||row.size()!=11||!value32(row[0],id)||id==UINT32_MAX||!value8(row[3],kind))return false;
        nextId=std::max(nextId,id+1);
        if(kind==30){
            std::uint32_t rows=0,cols=0;
            if(cullId!=UINT32_MAX||!value32(row[6],rows)||rows!=1||!value8(row[7],cols)||cols!=1)return false;
            cullId=id;
        }
    }
    const bool explicitCull=cullId!=UINT32_MAX;
    if(!explicitCull){
        if(nextId==UINT32_MAX)return false;
        cullId=nextId;
        primitives.push_back(doc.add({"i32 "+std::to_string(cullId),"!\"SV_CullPrimitive\"","i8 1","i8 30",
            doc.add({"i32 0"}),"i8 1","i32 1","i8 1","i32 -1","i8 -1",doc.add({"i32 3","i32 1"})}));
        signatures[2]=doc.add(primitives);doc.set(entry[2],signatures);
    }
    std::string prefix="asb.mesh.cull.";
    while(original.find(prefix)!=std::string_view::npos)prefix+='x';
    const auto signCount=vertices*components;
    const auto indexCount=maximumPrimitives*primitiveVertices;
    const auto arrayType=[](std::uint32_t n){return "["+std::to_string(n)+" x i32]";};
    const auto signs="@"+prefix+"signs",indices="@"+prefix+"indices",flags="@"+prefix+"flags";
    const auto signType=arrayType(signCount+1),indexType=arrayType(indexCount+1),flagType=arrayType(maximumPrimitives+1);
    std::string globals=signs+" = addrspace(3) global "+signType+" undef, align 4\n"+
        indices+" = addrspace(3) global "+indexType+" undef, align 4\n";
    if(explicitCull)globals+=flags+" = addrspace(3) global "+flagType+" undef, align 4\n";
    const auto entryCount="%"+prefix+"count";
    const auto insertStore=[&](std::string &out,const std::string &name,const std::string &array,const std::string &type,
        const std::string &index,const std::string &value,std::uint32_t limit){
        out+="  "+name+".valid = icmp ult i32 "+index+", "+std::to_string(limit)+"\n";
        out+="  "+name+".safe = select i1 "+name+".valid, i32 "+index+", i32 "+std::to_string(limit)+"\n";
        out+="  "+name+".ptr = getelementptr "+type+", "+type+" addrspace(3)* "+array+", i32 0, i32 "+name+".safe\n";
        out+="  store i32 "+value+", i32 addrspace(3)* "+name+".ptr, align 4\n";
    };
    const auto insertLoad=[&](std::string &out,const std::string &name,const std::string &array,const std::string &type,const std::string &index){
        out+="  "+name+".ptr = getelementptr "+type+", "+type+" addrspace(3)* "+array+", i32 0, i32 "+index+"\n";
        out+="  "+name+" = load i32, i32 addrspace(3)* "+name+".ptr, align 4\n";
    };
    std::size_t begin=0,end=0;
    const auto entryAt=entry[0].find('@');
    if(entryAt==std::string::npos)return false;
    const auto entryName=entry[0].substr(entryAt);
    for(std::size_t i=0;i<doc.lines.size();++i){
        const auto code=rawCode(doc.lines[i]);
        if(begins(code,"define ")){
            if(begin||code.find(entryName+"(")==std::string_view::npos)return false;
            begin=i;
        }else if(begin&&!end&&code=="}")end=i;
    }
    if(!begin||end<=begin+1)return false;
    std::vector<std::string> lines=doc.lines;
    const auto qualified="%"+prefix;
    bool counts=false,emitted=false,cullWritten=!explicitCull;
    std::set<std::uint32_t> written;
    std::size_t exits=0;
    for(std::size_t i=begin+1;i<end;++i){
        const auto code=rawCode(lines[i]);
        if(code=="ret void"){lines[i]="  br label %"+prefix+"finish";++exits;continue;}
        RawCall call;
        if(!rawCall(lines[i],call))continue;
        std::uint32_t op=0;if(call.args.empty()||!value32(call.args[0],op))return false;
        const auto name=qualified+std::to_string(i);
        std::string extra;
        if(op==168&&call.name=="@dx.op.setMeshOutputCounts"){
            if(call.args.size()!=3||!begins(call.args[2],"i32 "))return false;
            extra="  store "+call.args[2]+", i32* "+entryCount+", align 4\n";
            counts=true;
        }else if(op==171&&begins(call.name,"@dx.op.storeVertexOutput.")){
            std::uint32_t id=0,col=0;
            if(call.args.size()!=6||!value32(call.args[1],id))return false;
            const auto it=planes.find(id);if(it==planes.end())continue;
            const auto &plane=it->second;
            if(call.name!="@dx.op.storeVertexOutput.f32"||!begins(call.args[2],"i32 ")||
                !value8(call.args[3],col)||col>=plane.cols||!begins(call.args[4],"float ")||!begins(call.args[5],"i32 "))return false;
            const auto row=call.args[2].substr(4),vertex=call.args[5].substr(4);
            extra+="  "+name+".rowvalid = icmp ult i32 "+row+", "+std::to_string(plane.rows)+"\n";
            extra+="  "+name+".vertexvalid = icmp ult i32 "+vertex+", "+std::to_string(vertices)+"\n";
            extra+="  "+name+".inrange = and i1 "+name+".rowvalid, "+name+".vertexvalid\n";
            extra+="  "+name+".plane = mul i32 "+row+", "+std::to_string(plane.cols)+"\n";
            extra+="  "+name+".component = add i32 "+name+".plane, "+std::to_string(plane.base+col)+"\n";
            extra+="  "+name+".base = mul i32 "+vertex+", "+std::to_string(components)+"\n";
            extra+="  "+name+".index = add i32 "+name+".base, "+name+".component\n";
            extra+="  "+name+".bounded = select i1 "+name+".inrange, i32 "+name+".index, i32 "+std::to_string(signCount)+"\n";
            extra+="  "+name+".negative = fcmp olt "+call.args[4]+", 0.000000e+00\n";
            extra+="  "+name+".sign = zext i1 "+name+".negative to i32\n";
            insertStore(extra,name+".store",signs,signType,name+".bounded",name+".sign",signCount);
            written.insert(id);
        }else if(op==169&&call.name=="@dx.op.emitIndices"){
            if(call.args.size()!=5||!begins(call.args[1],"i32 "))return false;
            const auto primitive=call.args[1].substr(4);
            extra+="  "+name+".inrange = icmp ult i32 "+primitive+", "+std::to_string(maximumPrimitives)+"\n";
            extra+="  "+name+".base = mul i32 "+primitive+", "+std::to_string(primitiveVertices)+"\n";
            for(std::uint32_t j=0;j<primitiveVertices;++j){
                if(!begins(call.args[j+2],"i32 "))return false;
                const auto n=name+".vertex"+std::to_string(j),value=call.args[j+2].substr(4);
                extra+="  "+n+".valid = icmp ult i32 "+value+", "+std::to_string(vertices)+"\n";
                extra+="  "+n+".value = select i1 "+n+".valid, i32 "+value+", i32 0\n";
                extra+="  "+n+".index = add i32 "+name+".base, "+std::to_string(j)+"\n";
                extra+="  "+n+".bounded = select i1 "+name+".inrange, i32 "+n+".index, i32 "+std::to_string(indexCount)+"\n";
                insertStore(extra,n+".store",indices,indexType,n+".bounded",n+".value",indexCount);
            }
            emitted=true;
        }else if(explicitCull&&op==172&&begins(call.name,"@dx.op.storePrimitiveOutput.")){
            std::uint32_t id=0;
            if(call.args.size()!=6||!value32(call.args[1],id))return false;
            if(id!=cullId)continue;
            if(call.name!="@dx.op.storePrimitiveOutput.i32"||call.args[2]!="i32 0"||call.args[3]!="i8 0"||
                !begins(call.args[4],"i32 ")||!begins(call.args[5],"i32 "))return false;
            insertStore(extra,name,flags,flagType,call.args[5].substr(4),call.args[4].substr(4),maximumPrimitives);
            lines[i].clear();cullWritten=true;
        }
        if(!extra.empty())lines[i]+="\n"+extra;
    }
    if(!counts||!emitted||!exits||!cullWritten||written.size()!=planes.size())return false;
    std::string prolog="  "+entryCount+" = alloca i32, align 4\n  store i32 0, i32* "+entryCount+", align 4\n";
    std::size_t insertion=begin+1;
    while(insertion<end&&rawCode(lines[insertion]).empty())++insertion;
    if(insertion<end&&rawCode(lines[insertion]).back()==':')++insertion;
    std::string finish=prefix+"finish:\n";
    finish+="  call void @dx.op.barrier(i32 80, i32 9)\n";
    finish+="  "+qualified+"thread = call i32 @dx.op.flattenedThreadIdInGroup.i32(i32 96)\n";
    finish+="  "+qualified+"actual = load i32, i32* "+entryCount+", align 4\n";
    finish+="  "+qualified+"countvalid = icmp ule i32 "+qualified+"actual, "+std::to_string(maximumPrimitives)+"\n";
    finish+="  "+qualified+"limit = select i1 "+qualified+"countvalid, i32 "+qualified+"actual, i32 "+std::to_string(maximumPrimitives)+"\n";
    finish+="  br label %"+prefix+"loop\n"+prefix+"loop:\n";
    finish+="  "+qualified+"primitive = phi i32 [ "+qualified+"thread, %"+prefix+"finish ], [ "+qualified+"next, %"+prefix+"body ]\n";
    finish+="  "+qualified+"more = icmp ult i32 "+qualified+"primitive, "+qualified+"limit\n";
    finish+="  br i1 "+qualified+"more, label %"+prefix+"body, label %"+prefix+"done\n"+prefix+"body:\n";
    finish+="  "+qualified+"indexbase = mul i32 "+qualified+"primitive, "+std::to_string(primitiveVertices)+"\n";
    for(std::uint32_t j=0;j<primitiveVertices;++j){
        const auto n=qualified+"v"+std::to_string(j);
        finish+="  "+n+".index = add i32 "+qualified+"indexbase, "+std::to_string(j)+"\n";
        insertLoad(finish,n,indices,indexType,n+".index");
        finish+="  "+n+".valid = icmp ult i32 "+n+", "+std::to_string(vertices)+"\n";
        finish+="  "+n+".safe = select i1 "+n+".valid, i32 "+n+", i32 0\n";
        finish+="  "+n+".base = mul i32 "+n+".safe, "+std::to_string(components)+"\n";
    }
    std::string total="false";
    for(std::uint32_t c=0;c<components;++c){
        std::string negative="true";
        for(std::uint32_t j=0;j<primitiveVertices;++j){
            const auto n=qualified+"v"+std::to_string(j)+".c"+std::to_string(c);
            finish+="  "+n+".index = add i32 "+qualified+"v"+std::to_string(j)+".base, "+std::to_string(c)+"\n";
            insertLoad(finish,n,signs,signType,n+".index");
            finish+="  "+n+".negative = icmp ne i32 "+n+", 0\n";
            finish+="  "+n+".all = and i1 "+negative+", "+n+".negative\n";
            negative=n+".all";
        }
        const auto n=qualified+"any"+std::to_string(c);
        finish+="  "+n+" = or i1 "+total+", "+negative+"\n";total=n;
    }
    if(explicitCull){
        insertLoad(finish,qualified+"explicit",flags,flagType,qualified+"primitive");
        finish+="  "+qualified+"wasculled = icmp ne i32 "+qualified+"explicit, 0\n";
        finish+="  "+qualified+"combined = or i1 "+total+", "+qualified+"wasculled\n";total=qualified+"combined";
    }
    finish+="  "+qualified+"value = zext i1 "+total+" to i32\n";
    finish+="  call void @dx.op.storePrimitiveOutput.i32(i32 172, i32 "+std::to_string(cullId)+", i32 0, i8 0, i32 "+qualified+"value, i32 "+qualified+"primitive)\n";
    finish+="  "+qualified+"next = add i32 "+qualified+"primitive, "+std::to_string(groupSize)+"\n";
    finish+="  br label %"+prefix+"loop\n"+prefix+"done:\n  ret void\n";
    std::string declarations;
    if(original.find("declare void @dx.op.barrier(")==std::string_view::npos)
        declarations+="declare void @dx.op.barrier(i32, i32) nounwind\n";
    if(original.find("declare i32 @dx.op.flattenedThreadIdInGroup.i32(")==std::string_view::npos)
        declarations+="declare i32 @dx.op.flattenedThreadIdInGroup.i32(i32) nounwind readnone\n";
    if(original.find("declare void @dx.op.storePrimitiveOutput.i32(")==std::string_view::npos)
        declarations+="declare void @dx.op.storePrimitiveOutput.i32(i32, i32, i32, i8, i32, i32) nounwind\n";
    for(std::size_t i=0;i<lines.size();++i){
        if(i==begin)variant+=globals;
        if(i==insertion)variant+=prolog;
        if(i==end)variant+=finish;
        const auto code=rawCode(lines[i]);
        if(!declarations.empty()&&i>end&&(begins(code,"attributes ")||begins(code,"!"))){
            variant+=declarations;declarations.clear();
        }
        variant+=lines[i]+"\n";
    }
    variant+=declarations;
    return true;
}

bool projectCullDistanceModule(std::string_view original,ShaderStage stage,std::string_view cull,std::string_view clip,
    std::string &variant,std::uint32_t linkage)
{
    variant.clear();
    if(cull.empty()||clip.empty()||(linkage&~3u)||(stage!=ShaderStage::Vertex&&stage!=ShaderStage::Hull&&
        stage!=ShaderStage::Domain&&stage!=ShaderStage::Geometry&&stage!=ShaderStage::Fragment))return false;
    ModuleText doc(original);Fields models,model,entries,entry,signatures;
    if(!doc.get("!dx.shaderModel",models)||models.size()!=1||!doc.get(models[0],model)||model.size()!=3||
        model[0]!="!\""+std::string(stageInfo[static_cast<unsigned>(stage)].name)+"\""||
        !doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entries[0],entry)||entry.size()!=5||
        entry[2]=="null"||!doc.get(entry[2],signatures)||signatures.size()!=3)return false;
    const auto slots=linkage?linkage:stage==ShaderStage::Fragment?1u:2u;
    const bool legacy=original.find("!\"dxbc2dxil ")!=std::string_view::npos;
    bool changed=false,routed=false;
    for(unsigned slot=0;slot<2;++slot){
        if(!(slots&(1u<<slot))||signatures[slot]=="null")continue;
        Fields elements;if(!doc.get(signatures[slot],elements))return false;
        bool projected=false;
        for(auto &ref:elements){
            Fields element;std::uint32_t kind=0;
            if(!doc.get(ref,element)||element.size()!=11||!value8(element[3],kind))return false;
            if(kind==4||kind==5){
                routed|=linkage!=0;
                if(legacy&&stage==ShaderStage::Fragment&&element[5]=="i8 0"){
                    element[5]="i8 1";ref=doc.add(element);projected=true;
                }
            }
            if(kind!=6&&kind!=7)continue;
            element[1]="!\""+std::string(kind==6?clip:cull)+"\"";
            element[3]="i8 0";ref=doc.add(element);projected=true;
        }
        if(projected){signatures[slot]=doc.add(elements);changed=true;}
    }
    if(!changed&&!routed)return false;
    if(changed)doc.set(entry[2],signatures);
    if(!refreshViewArrayIndexFlag(doc,entry,signatures))return false;
    doc.set(entries[0],entry);
    if(legacy){
        if((stage==ShaderStage::Hull||stage==ShaderStage::Domain)&&!normalizeLegacyTessellationStage(doc,entry,stage))return false;
        if(!normalizeLegacyModule(doc))return false;
    }
    for(const auto &line:doc.lines)variant+=line+"\n";
    return true;
}

bool projectFixedDepthBiasModule(std::string_view original,std::string &variant)
{
    variant.clear();
    ModuleText doc(original);
    Fields models,model,entries,entry,signatures,inputs,outputs,properties;
    std::uint32_t minor=0;
    if(!doc.get("!dx.shaderModel",models)||models.size()!=1||!doc.get(models[0],model)||model.size()!=3||
        model[0]!="!\"ps\""||!value32(model[2],minor)||!doc.get("!dx.entryPoints",entries)||entries.size()!=1||
        !doc.get(entries[0],entry)||entry.size()!=5)return false;
    if(entry[4]!="null"){
        if(!doc.get(entry[4],properties)||properties.size()%2)return false;
        for(std::size_t i=0;i<properties.size();i+=2){
            std::uint32_t tag=0;std::uint64_t flags=0;
            if(!value32(properties[i],tag))return false;
            if(!tag&&(!value64(properties[i+1],flags)||(flags&8)))return false;
        }
    }
    if(entry[2]=="null"){signatures={"null","null","null"};entry[2]=doc.add(signatures);}
    else if(!doc.get(entry[2],signatures)||signatures.size()!=3)return false;
    if(signatures[0]!="null"&&!doc.get(signatures[0],inputs))return false;
    if(signatures[1]!="null"&&!doc.get(signatures[1],outputs))return false;
    std::uint32_t position=UINT32_MAX,inputId=0,inputReg=0,depthId=0;
    for(const auto &ref:inputs){
        Fields row;std::uint32_t id=0,kind=0,start=0,rows=0;
        if(!doc.get(ref,row)||row.size()!=11||!value32(row[0],id)||id==UINT32_MAX||
            !value8(row[3],kind)||!value32(row[8],start)||!value32(row[6],rows))return false;
        inputId=std::max(inputId,id+1);
        if(start!=UINT32_MAX){if(start>=32||rows>32-start)return false;inputReg=std::max(inputReg,start+rows);}
        if(kind==3){
            std::uint32_t cols=0,component=0,interp=0;
            if(position!=UINT32_MAX||!value8(row[2],component)||component!=9||!value8(row[7],cols)||cols<3||
                !value8(row[5],interp)||start==UINT32_MAX)return false;
            position=id;
            if(!interp){row[5]="i8 4";doc.set(ref,row);}
        }
    }
    for(const auto &ref:outputs){
        Fields row;std::uint32_t id=0,kind=0;
        if(!doc.get(ref,row)||row.size()!=11||!value32(row[0],id)||id==UINT32_MAX||!value8(row[3],kind))return false;
        if(kind==17||kind==18||kind==19)return false;
        depthId=std::max(depthId,id+1);
    }
    const auto semantic=doc.add({"i32 0"});
    if(position==UINT32_MAX){
        if(inputReg>=32)return false;
        position=inputId;
        inputs.push_back(doc.add({"i32 "+std::to_string(position),"!\"SV_Position\"","i8 9","i8 3",semantic,"i8 4",
            "i32 1","i8 4","i32 "+std::to_string(inputReg),"i8 0","null"}));
        if(signatures[0]=="null")signatures[0]=doc.add(inputs);else doc.set(signatures[0],inputs);
    }
    outputs.push_back(doc.add({"i32 "+std::to_string(depthId),"!\"SV_Depth\"","i8 9","i8 17",semantic,"i8 0",
        "i32 1","i8 1","i32 -1","i8 -1","null"}));
    if(signatures[1]=="null")signatures[1]=doc.add(outputs);else doc.set(signatures[1],outputs);
    doc.set(entry[2],signatures);
    std::string prefix="asb.fixed.depth.";
    while(original.find(prefix)!=std::string_view::npos)prefix+='x';
    std::string types,declarations,prolog,data;
    if(!driverConstantLoad(doc,entry,original,prefix,"ASB_FixedDepthBias",fixedDepthBiasSpace,5,minor,
        types,declarations,prolog,data))return false;
    doc.set(entries[0],entry);
    auto declare=[&](std::string_view name,std::string_view declaration){
        if(original.find(std::string(name)+"(")==std::string_view::npos)declarations+="declare "+std::string(declaration)+"\n";
    };
    declare("@dx.op.loadInput.f32","float @dx.op.loadInput.f32(i32, i32, i32, i8, i32) nounwind readnone");
    declare("@dx.op.storeOutput.f32","void @dx.op.storeOutput.f32(i32, i32, i32, i8, float) nounwind");
    declare("@dx.op.unary.f32","float @dx.op.unary.f32(i32, float) nounwind readnone");
    declare("@dx.op.binary.f32","float @dx.op.binary.f32(i32, float, float) nounwind readnone");
    const auto name=[&](std::string_view value){return "%"+prefix+std::string(value);};
    const auto emit=[&](std::string_view result,const std::string &instruction){
        const auto value=name(result);prolog+="  "+value+" = "+instruction+"\n";return value;
    };
    const auto maximumData=emit("max.data","call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle "+name("handle")+", i32 1)");
    const auto constant=emit("constant","bitcast i32 "+emit("constant.raw","extractvalue %dx.types.CBufRet.i32 "+data+", 0")+" to float");
    const auto slope=emit("slope","bitcast i32 "+emit("slope.raw","extractvalue %dx.types.CBufRet.i32 "+data+", 1")+" to float");
    const auto clamp=emit("clamp","bitcast i32 "+emit("clamp.raw","extractvalue %dx.types.CBufRet.i32 "+data+", 2")+" to float");
    const auto minimum=emit("minimum","bitcast i32 "+emit("minimum.raw","extractvalue %dx.types.CBufRet.i32 "+data+", 3")+" to float");
    const auto maximum=emit("maximum","bitcast i32 "+emit("maximum.raw","extractvalue %dx.types.CBufRet.i32 "+maximumData+", 0")+" to float");
    const auto z=emit("position","call float @dx.op.loadInput.f32(i32 4, i32 "+std::to_string(position)+", i32 0, i8 2, i32 undef)");
    const auto dx=emit("dx","call float @dx.op.unary.f32(i32 83, float "+z+")");
    const auto dy=emit("dy","call float @dx.op.unary.f32(i32 84, float "+z+")");
    const auto absx=emit("absx","call float @dx.op.unary.f32(i32 6, float "+dx+")");
    const auto absy=emit("absy","call float @dx.op.unary.f32(i32 6, float "+dy+")");
    const auto maximumSlope=emit("maximum.slope","call float @dx.op.binary.f32(i32 35, float "+absx+", float "+absy+")");
    const auto fixed=emit("fixed","fmul float "+constant+", 0x3E70000020000000");
    const auto scaled=emit("scaled","fmul float "+slope+", "+maximumSlope);
    const auto zeroSlope=emit("slope.zero","fcmp oeq float "+slope+", 0.000000e+00");
    const auto slopeTerm=emit("slope.term","select i1 "+zeroSlope+", float 0.000000e+00, float "+scaled);
    const auto offset=emit("offset","fadd float "+fixed+", "+slopeTerm);
    const auto positive=emit("positive","fcmp ogt float "+clamp+", 0.000000e+00");
    const auto negative=emit("negative","fcmp olt float "+clamp+", 0.000000e+00");
    const auto clampedUp=emit("clamp.up","call float @dx.op.binary.f32(i32 36, float "+offset+", float "+clamp+")");
    const auto clampedDown=emit("clamp.down","call float @dx.op.binary.f32(i32 35, float "+offset+", float "+clamp+")");
    const auto limited=emit("limited","select i1 "+positive+", float "+clampedUp+", float "+offset);
    const auto bias=emit("bias","select i1 "+negative+", float "+clampedDown+", float "+limited);
    const auto biased=emit("biased","fadd float "+z+", "+bias);
    const auto lower=emit("lower","call float @dx.op.binary.f32(i32 35, float "+biased+", float "+minimum+")");
    const auto clamped=emit("clamped","call float @dx.op.binary.f32(i32 36, float "+lower+", float "+maximum+")");
    const auto bits=emit("unorm.bits","bitcast float "+clamped+" to i32");
    const auto exponent=emit("unorm.exponent","and i32 "+emit("unorm.exponent.raw","lshr i32 "+bits+", 23")+", 255");
    const auto mantissa=emit("unorm.mantissa","or i32 "+emit("unorm.fraction","and i32 "+bits+", 8388607")+", 8388608");
    const auto below=emit("unorm.below","icmp ult i32 "+exponent+", 102");
    const auto above=emit("unorm.above","icmp ugt i32 "+exponent+", 125");
    const auto shiftRaw=emit("unorm.shift.raw","sub i32 126, "+exponent);
    const auto shiftLow=emit("unorm.shift.low","select i1 "+below+", i32 24, i32 "+shiftRaw);
    const auto shift=emit("unorm.shift","select i1 "+above+", i32 1, i32 "+shiftLow);
    const auto divisor=emit("unorm.divisor","shl i32 1, "+shift);
    const auto mask=emit("unorm.mask","sub i32 "+divisor+", 1");
    const auto remainder=emit("unorm.remainder","and i32 "+mantissa+", "+mask);
    const auto half=emit("unorm.half","lshr i32 "+divisor+", 1");
    const auto round=emit("unorm.round","zext i1 "+emit("unorm.round.test","icmp ugt i32 "+remainder+", "+half)+" to i32");
    const auto quotient=emit("unorm.quotient","lshr i32 "+mantissa+", "+shift);
    const auto scaledUNorm=emit("unorm.scaled","add i32 "+quotient+", "+round);
    const auto subtract=emit("unorm.upper.sub","zext i1 "+emit("unorm.upper.test","icmp ugt i32 "+mantissa+", 8388608")+" to i32");
    const auto upper=emit("unorm.upper","sub i32 "+mantissa+", "+subtract);
    const auto halfExp=emit("unorm.half.exp","icmp eq i32 "+exponent+", 126");
    const auto oneExp=emit("unorm.one.exp","icmp uge i32 "+exponent+", 127");
    const auto middle=emit("unorm.middle","select i1 "+halfExp+", i32 "+upper+", i32 "+scaledUNorm);
    const auto nearOne=emit("unorm.near.one","select i1 "+oneExp+", i32 16777215, i32 "+middle);
    const auto negativeDepth=emit("unorm.negative","icmp slt i32 "+bits+", 0");
    const auto nanDepth=emit("unorm.nan","fcmp uno float "+clamped+", "+clamped);
    const auto zero=emit("unorm.zero","or i1 "+below+", "+emit("unorm.invalid","or i1 "+negativeDepth+", "+nanDepth));
    const auto integer=emit("unorm.integer","select i1 "+zero+", i32 0, i32 "+nearOne);
    const auto fixedFloat=emit("unorm.float","uitofp i32 "+integer+" to float");
    const auto normalized=emit("unorm.normalized","fmul float "+fixedFloat+", 0x3E70000000000000");
    const auto normalBits=emit("unorm.normal.bits","bitcast float "+normalized+" to i32");
    const auto correction=emit("unorm.correction","zext i1 "+emit("unorm.nonzero","icmp ne i32 "+integer+", 0")+" to i32");
    const auto exactBits=emit("unorm.exact.bits","add i32 "+normalBits+", "+correction);
    const auto final=emit("final","bitcast i32 "+exactBits+" to float");
    const auto entryStart=entry[0].find('@');
    if(entryStart==std::string::npos)return false;
    const auto entryName=entry[0].substr(entryStart);
    bool inEntry=false,inserted=false,stored=false;
    for(auto &line:doc.lines){
        const auto code=rawCode(line);
        if(begins(code,"define ")){inEntry=code.find(entryName+"(")!=std::string_view::npos;continue;}
        if(code=="}"){inEntry=false;continue;}
        if(!inEntry||code.empty()||code.back()==':')continue;
        RawCall call;
        if(rawCall(line,call)&&call.name=="@dx.op.loadInput.f32"&&call.args.size()==5){
            std::uint32_t id=0,column=0;
            if(!value32(call.args[1],id)||!value8(call.args[3],column))return false;
            if(id==position&&column==2){
                if(call.result.empty())return false;
                line="  "+call.result+" = select i1 true, float "+biased+", float "+biased;
            }
        }
        if(code=="ret void"){
            line="  call void @dx.op.storeOutput.f32(i32 5, i32 "+std::to_string(depthId)+", i32 0, i8 0, float "+final+")\n"+line;
            stored=true;
        }
        if(!inserted){line=prolog+line;inserted=true;}
    }
    if(!inserted||!stored)return false;
    if(original.find("!\"dxbc2dxil ")!=std::string_view::npos&&!normalizeLegacyModule(doc))return false;
    bool typesWritten=false,declarationsWritten=false;
    for(const auto &line:doc.lines){
        const auto code=rawCode(line);
        if(!typesWritten&&(begins(code,"define ")||begins(code,"declare ")||begins(code,"@"))){variant+=types;typesWritten=true;}
        if(!declarationsWritten&&(begins(code,"attributes ")||begins(code,"!"))){variant+=declarations;declarationsWritten=true;}
        variant+=line+"\n";
    }
    return typesWritten&&declarationsWritten;
}

bool projectStreamOutputInstanceModule(std::string_view original,std::string &variant)
{
    variant.clear();
    ModuleText doc(original);
    Fields models,model,entries,entry,signatures,inputs;
    std::uint32_t minor=0;
    if(!doc.get("!dx.shaderModel",models)||models.size()!=1||!doc.get(models[0],model)||model.size()!=3||
        model[0]!="!\"vs\""||!value32(model[2],minor)||!doc.get("!dx.entryPoints",entries)||entries.size()!=1||
        !doc.get(entries[0],entry)||entry.size()!=5)return false;
    if(entry[2]=="null")return true;
    if(!doc.get(entry[2],signatures)||signatures.size()!=3)return false;
    if(signatures[0]=="null")return true;
    if(!doc.get(signatures[0],inputs))return false;
    std::set<std::uint32_t> ids;
    for(const auto &ref:inputs){
        Fields row;std::uint32_t id=0,kind=0;
        if(!doc.get(ref,row)||row.size()!=11||!value32(row[0],id)||!value8(row[3],kind))return false;
        if(kind==2)ids.insert(id);
    }
    if(ids.empty())return true;
    const auto entryStart=entry[0].find('@');
    if(entryStart==std::string::npos)return false;
    const auto entryName=entry[0].substr(entryStart);
    std::string prefix="asb.stream.instance.";
    while(original.find(prefix)!=std::string_view::npos)prefix+='x';
    const auto offset="%"+prefix+"offset";
    bool inEntry=false,changed=false;
    std::size_t first=SIZE_MAX,serial=0;
    for(std::size_t i=0;i<doc.lines.size();++i){
        auto &line=doc.lines[i];
        const auto code=rawCode(line);
        if(begins(code,"define ")){inEntry=code.find(entryName+"(")!=std::string_view::npos;continue;}
        if(code=="}"){inEntry=false;continue;}
        if(inEntry&&first==SIZE_MAX&&!code.empty()&&code.back()!=':')first=i;
        RawCall c;
        if(!rawCall(line,c)||c.name!="@dx.op.loadInput.i32"||c.args.size()!=5)continue;
        std::uint32_t id=0;
        if(!value32(c.args[1],id))return false;
        if(!ids.count(id))continue;
        if(!inEntry||c.result.empty())return false;
        const auto raw="%"+prefix+std::to_string(serial++);
        line=rawRender(c,c.args,raw,true)+"  "+c.result+" = add i32 "+raw+", "+offset;
        changed=true;
    }
    if(!changed)return true;
    if(first==SIZE_MAX)return false;
    std::string types,declarations,prolog,data;
    if(!driverConstantLoad(doc,entry,original,prefix,"ASB_StreamOutputInstance",streamOutputInstanceSpace,1,minor,
        types,declarations,prolog,data))return false;
    doc.set(entries[0],entry);
    prolog+="  "+offset+" = extractvalue %dx.types.CBufRet.i32 "+data+", 0\n";
    doc.lines[first]=prolog+doc.lines[first];
    if(original.find("!\"dxbc2dxil ")!=std::string_view::npos&&!normalizeLegacyModule(doc))return false;
    bool typesWritten=false,declarationsWritten=false;
    for(const auto &line:doc.lines){
        const auto code=rawCode(line);
        if(!typesWritten&&(begins(code,"define ")||begins(code,"declare ")||begins(code,"@"))){variant+=types;typesWritten=true;}
        if(!declarationsWritten&&(begins(code,"attributes ")||begins(code,"!"))){variant+=declarations;declarationsWritten=true;}
        variant+=line+"\n";
    }
    return typesWritten&&declarationsWritten;
}

bool forwardStreamOutputInstanceModule(std::string_view original,std::string &variant)
{
    variant.clear();
    ModuleText doc(original);
    Fields entries,entry;
    std::uint32_t instance=UINT32_MAX,output=0;
    if(!doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entries[0],entry)||entry.size()!=5||
        !findOrAddVertexSystemInputs(doc,entry,nullptr,&instance)||!appendStreamLink(doc,entry,true,output))return false;
    const auto at=entry[0].find('@');
    if(at==std::string::npos)return false;
    const auto symbol=entry[0].substr(at)+"(";
    std::string prefix="asb.so.instance.";
    while(original.find(prefix)!=std::string_view::npos)prefix+='x';
    std::string declarations;
    if(original.find("@dx.op.loadInput.i32(")==std::string_view::npos)
        declarations+="declare i32 @dx.op.loadInput.i32(i32, i32, i32, i8, i32)\n";
    if(original.find("@dx.op.storeOutput.i32(")==std::string_view::npos)
        declarations+="declare void @dx.op.storeOutput.i32(i32, i32, i32, i8, i32)\n";
    bool inEntry=false,declared=false,changed=false;
    std::size_t serial=0;
    for(const auto &line:doc.lines){
        const auto text=rawCode(line);
        if(begins(text,"define "))inEntry=text.find(symbol)!=std::string_view::npos;
        if(text=="}")inEntry=false;
        if(inEntry&&text=="ret void"){
            const auto value="%"+prefix+std::to_string(serial++);
            variant+="  "+value+" = call i32 @dx.op.loadInput.i32(i32 4, i32 "+std::to_string(instance)+
                ", i32 0, i8 0, i32 undef)\n  call void @dx.op.storeOutput.i32(i32 5, i32 "+std::to_string(output)+
                ", i32 0, i8 0, i32 "+value+")\n";
            changed=true;
        }
        if(!declared&&(begins(text,"attributes ")||begins(text,"!"))){
            variant+=declarations;declared=true;
        }
        variant+=line+"\n";
    }
    return changed&&declared;
}

bool limitGeometryEmissionsModule(std::string_view original,std::string &variant)
{
    variant.clear();
    if(original.find("%asb.gs.limit.")!=std::string_view::npos||original.find("%asb.query.")!=std::string_view::npos)return false;
    ModuleText doc(original);
    Fields entries,entry;
    GeometryStreamCapture capture;
    if(!doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entries[0],entry)||
        entry.size()!=5||!begins(entry[0],"void ()* @")||!geometryStreamState(doc,entry,capture)||!capture.maxVertices)return false;
    const auto at=entry[0].find('@');
    if(at==std::string::npos)return false;
    const auto symbol=entry[0].substr(at)+"(";
    auto begin=doc.lines.size(),end=begin;
    for(std::size_t i=0;i<doc.lines.size();++i){
        const auto text=rawCode(doc.lines[i]);
        if(begins(text,"define ")&&text.find(symbol)!=std::string_view::npos)begin=i+1;
        if(i>=begin&&text=="}"){end=i;break;}
    }
    if(begin>=end)return false;

    std::map<std::size_t,std::string> emissions;
    std::set<std::string,std::less<>> visitedBlocks;
    std::string block="%0";
    bool backwardBranch=false;
    for(std::size_t i=begin;i<end;++i){
        const auto code=rawCode(doc.lines[i]);
        if(rawBlockLabel(doc.lines[i],block))visitedBlocks.insert(block);
        rawReferences(code,[&](std::string_view ref){
            const auto before=trim(code.substr(0,ref.data()-code.data()));
            if(before.size()>=5&&before.substr(before.size()-5)=="label"&&visitedBlocks.find(ref)!=visitedBlocks.end())
                backwardBranch=true;
        });
        RawCall call;
        if(rawCall(code,call)&&(call.name=="@dx.op.emitStream"||call.name=="@dx.op.emitThenCutStream"))
            emissions.emplace(i,block);
    }
    if(emissions.empty()||(!backwardBranch&&emissions.size()<capture.maxVertices))return false;
    while(begin<end){
        const auto code=rawCode(doc.lines[begin]);
        if(!code.empty()&&code.back()!=':'&&code.find(" = alloca ")==std::string_view::npos)break;
        ++begin;
    }
    if(begin>=end)return false;
    if(!backwardBranch&&emissions.size()==capture.maxVertices){
        auto after=emissions.rbegin()->first+1;
        while(after<end&&rawCode(doc.lines[after]).empty())++after;
        if(after+1==end&&rawCode(doc.lines[after])=="ret void")return false;
    }

    std::string prefix="asb.gs.limit.";
    while(original.find(prefix)!=std::string_view::npos)prefix+='x';
    const auto counter="%"+prefix+"vertices";
    const auto finish=prefix+"end";
    std::map<std::string,std::string,std::less<>> outgoing;
    for(const auto &[site,source]:emissions)
        outgoing[source]="%"+prefix+"resume."+std::to_string(site);
    for(std::size_t i=0;i<doc.lines.size();++i){
        if(i==begin)variant+="  "+counter+" = alloca i32, align 4\n  store i32 0, i32* "+counter+", align 4\n";
        if(i==end)variant+=finish+":\n  ret void\n";
        if(i>=begin&&i<end&&rawCode(doc.lines[i]).find(" = phi ")!=std::string_view::npos){
            const auto line=std::string_view(doc.lines[i]);
            std::size_t consumed=0;
            rawReferences(line,[&](std::string_view ref){
                const auto start=static_cast<std::size_t>(ref.data()-line.data());
                const auto stop=start+ref.size();
                const auto target=outgoing.find(ref);
                const auto before=trim(line.substr(0,start));
                if(target==outgoing.end()||before.empty()||before.back()!=','||
                    !begins(trim(line.substr(stop)),"]"))return;
                variant+=line.substr(consumed,start-consumed);
                variant+=target->second;
                consumed=stop;
            });
            variant+=line.substr(consumed);
            variant+='\n';
        }else variant+=doc.lines[i]+"\n";
        if(emissions.find(i)==emissions.end())continue;
        const auto id=std::to_string(i);
        const auto stem="%"+prefix+id;
        const auto resume=prefix+"resume."+id;
        variant+="  "+stem+".old = load i32, i32* "+counter+", align 4\n  "+stem+".next = add i32 "+stem+
            ".old, 1\n  store i32 "+stem+".next, i32* "+counter+", align 4\n  "+stem+".done = icmp eq i32 "+
            stem+".next, "+std::to_string(capture.maxVertices)+"\n  br i1 "+stem+".done, label %"+finish+
            ", label %"+resume+"\n"+resume+":\n";
    }
    return true;
}

bool markStreamOutputModule(std::string_view original,std::string &variant,std::uint32_t &marker)
{
    variant.clear();marker=0;
    ModuleText doc(original);
    Fields models,model,entries,entry,properties,gs,signatures,outputs;
    std::uint32_t maximum=0,streams=0,topology=0,instances=0;
    if(!doc.get("!dx.shaderModel",models)||models.size()!=1||!doc.get(models[0],model)||model.size()!=3||
        model[0]!="!\"gs\""||!doc.get("!dx.entryPoints",entries)||entries.size()!=1||
        !doc.get(entries[0],entry)||entry.size()!=5||!doc.get(entry[4],properties)||properties.size()%2||
        !doc.get(entry[2],signatures)||signatures.size()!=3||!doc.get(signatures[1],outputs))return false;
    for(std::size_t i=0;i<properties.size();i+=2){
        std::uint32_t tag=0;
        if(!value32(properties[i],tag))return false;
        if(tag==1&&(!doc.get(properties[i+1],gs)||gs.size()!=5||
            !value32(gs[1],maximum)||!value32(gs[2],streams)||!value32(gs[3],topology)||!value32(gs[4],instances)))return false;
    }
    const auto vertices=topology==1?1u:topology==3?2u:topology==5?3u:0u;
    if(!vertices||maximum!=vertices||streams!=1||instances!=1)return false;
    std::uint32_t id=0,reg=0;
    for(const auto &ref:outputs){
        Fields row;std::uint32_t index=0,start=0,rows=0;
        if(!doc.get(ref,row)||row.size()!=11||!value32(row[0],index)||index==UINT32_MAX||
            !value32(row[6],rows)||!value32(row[8],start)||start>=32||rows>32-start)return false;
        id=std::max(id,index+1);reg=std::max(reg,start+rows);
    }
    if(reg>=32)return false;
    std::string name="ASB_STREAM_VALID";
    while(original.find(name)!=std::string_view::npos)name+='X';
    const auto semantic=doc.add({"i32 0"});
    outputs.push_back(doc.add({"i32 "+std::to_string(id),"!\""+name+"\"","i8 5","i8 0",
        semantic,"i8 0","i32 1","i8 1","i32 "+std::to_string(reg),"i8 0","null"}));
    doc.set(signatures[1],outputs);
    bool emitted=false;
    for(auto &line:doc.lines){
        RawCall call;
        if(!rawCall(line,call)||(call.name!="@dx.op.emitStream"&&call.name!="@dx.op.emitThenCutStream"))continue;
        std::uint32_t stream=0;
        if(call.args.size()!=2||!value8(call.args[1],stream)||stream)return false;
        line="  call void @dx.op.storeOutput.i32(i32 5, i32 "+std::to_string(id)+
            ", i32 0, i8 0, i32 1)\n"+line;
        emitted=true;
    }
    if(!emitted)return false;
    if(original.find("!\"dxbc2dxil ")!=std::string_view::npos&&!normalizeLegacyModule(doc))return false;
    bool declaration=original.find("declare void @dx.op.storeOutput.i32(")!=std::string_view::npos;
    for(const auto &line:doc.lines){
        const auto code=rawCode(line);
        if(!declaration&&(begins(code,"attributes ")||begins(code,"!"))){
            variant+="declare void @dx.op.storeOutput.i32(i32, i32, i32, i8, i32) nounwind\n";
            declaration=true;
        }
        variant+=line+"\n";
    }
    if(!declaration)return false;
    marker=reg;
    return true;
}

namespace {
struct SamplingFootprint2D {
    std::string majorLength,minorLength,tapRatio;
    std::array<std::string,2> direction;
};

template<class Emit>
SamplingFootprint2D samplingFootprint2D(Emit &emit,const std::array<std::string,2> &dx,
    const std::array<std::string,2> &dy,const std::array<std::string,2> &extent,const std::string &maxAniso)
{
    const std::string zero="0.000000e+00",one="1.000000e+00",half="5.000000e-01";
    auto op=[&](const std::string &instruction,const std::string &a,const std::string &b){
        return emit(instruction+" float "+a+", "+b);
    };
    auto unary=[&](unsigned code,const std::string &value){
        return emit("call float @dx.op.unary.f32(i32 "+std::to_string(code)+", float "+value+")");
    };
    auto binary=[&](unsigned code,const std::string &a,const std::string &b){
        return emit("call float @dx.op.binary.f32(i32 "+std::to_string(code)+", float "+a+", float "+b+")");
    };
    auto select=[&](const std::string &condition,const std::string &a,const std::string &b){
        return emit("select i1 "+condition+", float "+a+", float "+b);
    };
    auto conjunction=[&](const std::string &a,const std::string &b){return emit("and i1 "+a+", "+b);};
    auto square=[&](const std::string &v){return op("fmul",v,v);};
    auto lengthSquared=[&](const std::array<std::string,2> &v){return op("fadd",square(v[0]),square(v[1]));};
    auto finite=[&](const std::string &v){return emit("call i1 @dx.op.isSpecialFloat.f32(i32 10, float "+v+")");};
    std::array<std::string,2> x,y;
    for(unsigned q=0;q<2;++q){
        x[q]=op("fmul",dx[q],extent[q]);y[q]=op("fmul",dy[q],extent[q]);
    }
    const auto xx=lengthSquared(x),yy=lengthSquared(y);
    const auto alongX=op("fcmp oge",xx,yy);
    const auto originalMajor=unary(24,binary(35,xx,yy));
    const auto det=unary(6,op("fsub",op("fmul",x[0],y[1]),op("fmul",x[1],y[0])));
    const auto dot=op("fadd",op("fmul",x[0],y[0]),op("fmul",x[1],y[1]));
    const auto a=op("fadd",square(x[0]),square(y[0]));
    const auto c=op("fadd",square(x[1]),square(y[1]));
    const auto b=op("fadd",op("fmul",x[0],x[1]),op("fmul",y[0],y[1]));
    const auto difference=op("fsub",a,c);
    const auto discriminant=unary(24,op("fadd",square(difference),op("fmul","4.000000e+00",square(b))));
    const auto eigen=op("fmul",half,op("fadd",op("fadd",a,c),discriminant));
    const auto ellipseMajor=unary(24,eigen);
    auto orthogonalize=conjunction(op("fcmp ogt",det,zero),op("fcmp one",dot,zero));
    orthogonalize=conjunction(orthogonalize,conjunction(finite(ellipseMajor),finite(det)));
    const auto uMajor=op("fcmp oge",a,c);
    const std::array<std::string,2> axis{
        select(uMajor,op("fsub",eigen,c),b),
        select(uMajor,b,op("fsub",eigen,a))};
    const auto axisLength=unary(24,lengthSquared(axis));
    orthogonalize=conjunction(orthogonalize,conjunction(finite(axisLength),op("fcmp ogt",axisLength,zero)));
    const auto safeAxis=select(orthogonalize,axisLength,one);
    const auto major=select(orthogonalize,ellipseMajor,originalMajor);
    const auto safeMajor=select(op("fcmp ogt",major,zero),major,one);
    const auto minor=binary(35,op("fdiv",det,safeMajor),op("fdiv",major,maxAniso));
    const auto safeMinor=select(op("fcmp ogt",minor,zero),minor,one);
    auto ratio=binary(36,maxAniso,binary(35,one,op("fdiv",major,safeMinor)));
    ratio=binary(35,one,op("fmul",ratio,binary(36,one,minor)));
    SamplingFootprint2D result{major,minor,ratio,{}};
    for(unsigned q=0;q<2;++q){
        const auto validExtent=select(op("fcmp ogt",extent[q],zero),extent[q],one);
        const auto transformed=op("fdiv",op("fmul",op("fdiv",axis[q],safeAxis),ellipseMajor),validExtent);
        result.direction[q]=select(orthogonalize,transformed,select(alongX,dx[q],dy[q]));
    }
    return result;
}
}

namespace {
bool projectComputeDerivativeLayout(ModuleText &doc,const std::string &prefix,std::size_t &serial,bool &flatId,bool &groupId)
{
    Fields validator,version;std::uint32_t major=0,minor=0;
    if(!doc.get("!dx.valver",validator)||validator.size()!=1||!doc.get(validator[0],version)||
        version.size()!=2||!value32(version[0],major)||!value32(version[1],minor)||major!=1)return false;
    if(minor<8)doc.set("!dx.valver",{doc.add({"i32 1","i32 8"})});
    Fields entries,entry,properties,threads,models,model,stageProperties;
    if(!doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entries[0],entry)||
        entry.size()!=5||!doc.get(entry[4],properties)||properties.size()%2||
        !doc.get("!dx.shaderModel",models)||models.size()!=1||!doc.get(models[0],model)||model.size()!=3)return false;
    const std::uint32_t threadTag=model[0]=="!\"cs\""?4u:model[0]=="!\"ms\""?9u:model[0]=="!\"as\""?10u:0u;
    if(!threadTag)return false;
    std::size_t threadProperty=properties.size();
    for(std::size_t i=0;i<properties.size();i+=2){
        std::uint32_t tag=0;
        if(!value32(properties[i],tag))return false;
        if(tag==threadTag){
            if(threadProperty!=properties.size())return false;
            if(threadTag==4){
                if(!doc.get(properties[i+1],threads))return false;
            }else{
                if(!doc.get(properties[i+1],stageProperties)||stageProperties.size()!=(threadTag==9?5u:2u)||
                    !doc.get(stageProperties[0],threads))return false;
            }
            if(threads.size()!=3)return false;
            threadProperty=i+1;
        }
    }
    std::array<std::uint32_t,3> group{};
    if(threadProperty==properties.size()||!value32(threads[0],group[0])||!value32(threads[1],group[1])||
        !value32(threads[2],group[2])||!group[0]||!group[1]||!group[2])return false;
    flatId=false;groupId=false;
    if(group[2]==1&&group[1]>1&&((group[0]&1u)||(group[1]&1u))){
        const auto count=std::uint64_t(group[0])*group[1];
        if(count%4||count>UINT32_MAX)return false;
        const auto layout=doc.add({"i32 "+std::to_string(count),"i32 1","i32 1"});
        if(threadTag==4)properties[threadProperty]=layout;
        else{stageProperties[0]=layout;properties[threadProperty]=doc.add(stageProperties);}
        entry[4]=doc.add(properties);doc.set(entries[0],entry);
        for(auto &line:doc.lines){
            RawCall call;std::uint32_t opcode=0,axis=0;
            if(!rawCall(line,call)||call.result.empty()||call.type!="i32"||call.args.size()!=2||
                !value32(call.args[0],opcode)||!value32(call.args[1],axis)||axis>2)continue;
            const bool dispatch=opcode==93&&call.name=="@dx.op.threadId.i32";
            const bool local=opcode==95&&call.name=="@dx.op.threadIdInGroup.i32";
            if(!dispatch&&!local)continue;
            if(!call.suffix.empty()&&!begins(call.suffix,","))return false;
            const auto tag="%"+prefix+"thread."+std::to_string(serial++)+".";
            std::string replacement;
            unsigned n=0;
            auto emit=[&](std::string rhs){
                const auto name=tag+std::to_string(n++);
                replacement+="  "+name+" = "+rhs+"\n";
                return name;
            };
            std::string localId="0";
            if(group[axis]>1){
                flatId=true;
                localId=emit("call i32 @dx.op.flattenedThreadIdInGroup.i32(i32 96)");
                if(axis==1)localId=emit("udiv i32 "+localId+", "+std::to_string(group[0]));
                localId=emit("urem i32 "+localId+", "+std::to_string(group[axis]));
            }
            std::string base="0";
            if(dispatch){
                groupId=true;
                base=emit("call i32 @dx.op.groupId.i32(i32 94, i32 "+std::to_string(axis)+")");
                if(group[axis]>1)base=emit("mul i32 "+base+", "+std::to_string(group[axis]));
            }
            replacement+="  "+call.result+" = add i32 "+base+", "+localId+call.suffix;
            line=std::move(replacement);
        }
    }
    return true;
}
}

bool legalizeMipMetadataModule(std::string_view original,const std::vector<MipDescriptorRange> &ranges,
    const std::vector<std::uint64_t> &unclampedSamplers,const std::vector<FeedbackStaticSampler> *feedbackSamplers,std::uint32_t companionCount,std::string &variant,bool &comparisonLowered)
{
    variant.clear();comparisonLowered=false;
    const bool feedback=feedbackSamplers&&original.find("@dx.op.writeSamplerFeedback")!=std::string_view::npos;
    const bool expandedComparison=original.find("@dx.op.sampleCmpGrad.")!=std::string_view::npos||
        original.find("@dx.op.sampleCmpBias.")!=std::string_view::npos;
    const bool lodQueries=original.find("@dx.op.calculateLOD.f32(")!=std::string_view::npos;
    const bool sparse=original.find("@dx.op.checkAccessFullyMapped")!=std::string_view::npos&&
        std::any_of(ranges.begin(),ranges.end(),[](const auto &r){return r.sparse;});
    bool multisample=false;
    if(std::any_of(ranges.begin(),ranges.end(),[](const auto &r){return r.multisample;})){
        for(auto at=original.find("@dx.op.annotateHandle(");at!=std::string_view::npos;){
            const auto previous=original.rfind('\n',at);
            const auto offset=previous==std::string_view::npos?0:previous+1;
            auto end=original.find('\n',at);
            if(end==std::string_view::npos)end=original.size();
            RawCall call;Fields flags;std::uint32_t kind=0;
            if(rawCall(original.substr(offset,end-offset),call)&&call.name=="@dx.op.annotateHandle"&&call.args.size()==3&&
                begins(call.args[2],"%dx.types.ResourceProperties ")&&
                tuple("!"+call.args[2].substr(sizeof("%dx.types.ResourceProperties ")-1),flags)&&flags.size()==2&&
                value32(flags[0],kind)&&(kind&4096u)&&((kind&255u)==3||(kind&255u)==8)){
                multisample=true;break;
            }
            if(end==original.size())break;
            at=original.find("@dx.op.annotateHandle(",end+1);
        }
    }
    const std::array<std::string_view,10> integerSampling{{"@dx.op.sample.i32","@dx.op.sampleLevel.i32","@dx.op.sampleBias.i32",
        "@dx.op.sampleGrad.i32","@dx.op.sample.i16","@dx.op.sampleLevel.i16","@dx.op.sampleBias.i16","@dx.op.sampleGrad.i16",
        "@dx.op.textureGather.i32","@dx.op.textureGather.i16"}};
    const bool packedStaticBorder=feedbackSamplers&&std::any_of(feedbackSamplers->begin(),feedbackSamplers->end(),
        [](const auto &sampler){return sampler.packedStaticRegister!=UINT32_MAX;});
    const bool packedBorder=packedStaticBorder||std::any_of(ranges.begin(),ranges.end(),[](const auto &r){return r.packedBorder;});
    const bool sampleLevel=original.find("@dx.op.sampleLevel.")!=std::string_view::npos;
    const bool comparisonSample=original.find("@dx.op.sampleCmp.")!=std::string_view::npos||
        original.find("@dx.op.sampleCmpLevelZero.")!=std::string_view::npos;
    const bool packedSample=packedBorder&&(original.find("@dx.op.sample.")!=std::string_view::npos||
        sampleLevel||comparisonSample||
        original.find("@dx.op.sampleBias.")!=std::string_view::npos||
        original.find("@dx.op.sampleGrad.")!=std::string_view::npos||original.find("@dx.op.textureGather.")!=std::string_view::npos);
    const bool structuredTriple=std::any_of(ranges.begin(),ranges.end(),[](const auto &r){return r.structuredTriple;})&&
        (original.find("@dx.op.bufferLoad.")!=std::string_view::npos||original.find("@dx.op.getDimensions(")!=std::string_view::npos);
    const bool sampleCounts=original.find("@dx.op.getDimensions(")!=std::string_view::npos&&
        std::any_of(ranges.begin(),ranges.end(),[](const auto &r){
            return !r.sampler&&!r.root&&(!r.uav||r.space==directDescriptorMetadataBinding)&&extendedViewMetadataStride(r.stride);
        });
    const bool direct=(feedback||sparse||multisample||sampleCounts||packedSample||sampleLevel||structuredTriple||expandedComparison||lodQueries||std::any_of(integerSampling.begin(),integerSampling.end(),[&](auto name){return original.find(name)!=std::string_view::npos;}))&&
        std::any_of(ranges.begin(),ranges.end(),[](const auto &r){return r.space==directDescriptorMetadataBinding;});
    const bool border=packedStaticBorder||std::any_of(ranges.begin(),ranges.end(),[](const auto &r){return r.border;});
    std::string directSamplerType="%struct.ASB_DirectSampler";
    while(original.find(directSamplerType)!=std::string_view::npos)directSamplerType+='x';
    const auto integerGather=[](const RawCall &call){
        return call.name=="@dx.op.textureGather.i32"||call.name=="@dx.op.textureGather.i16";
    };
    const auto gather=[&](const RawCall &call){
        return integerGather(call)||(packedBorder&&begins(call.name,"@dx.op.textureGather."));
    };
    const auto ordinarySample=[&](const RawCall &call){
        return begins(call.name,"@dx.op.sample.")||begins(call.name,"@dx.op.sampleLevel.")||
            begins(call.name,"@dx.op.sampleBias.")||begins(call.name,"@dx.op.sampleGrad.")||
            begins(call.name,"@dx.op.sampleCmpLevelZero.")||begins(call.name,"@dx.op.sampleCmp.")||gather(call);
    };
    if(ranges.empty()||(!feedback&&!sparse&&!multisample&&!sampleCounts&&!packedSample&&!structuredTriple&&!expandedComparison&&!lodQueries&&original.find("@dx.op.textureLoad.")==std::string_view::npos&&
        !sampleLevel&&
        (!border||(original.find("@dx.op.sample.")==std::string_view::npos&&
            original.find("@dx.op.sampleBias.")==std::string_view::npos&&original.find("@dx.op.sampleGrad.")==std::string_view::npos&&
            !comparisonSample&&original.find("@dx.op.textureGather.i32")==std::string_view::npos&&original.find("@dx.op.textureGather.i16")==std::string_view::npos))))return false;
    ModuleText doc(original);
    Fields names,resources,srvs,uavs,samplers,cbvs,models,model,entries,entry;
    std::uint32_t major=0,minor=0;
    if(!doc.get("!dx.shaderModel",models)||models.size()!=1||!doc.get(models[0],model)||model.size()!=3||
        !value32(model[1],major)||major!=6||!value32(model[2],minor)||
        !doc.get("!dx.entryPoints",entries)||entries.empty()||!doc.get(entries[0],entry)||entry.size()!=5)return false;
    const bool library=model[0]=="!\"lib\"";
    if(library){
        if(minor<3||minor>=6||entry[0]!="null"||feedback||sparse||multisample||structuredTriple||
            expandedComparison||lodQueries||direct)return false;
    }else if(entries.size()!=1)return false;
    const bool threadedDerivatives=model[0]=="!\"cs\""||model[0]=="!\"ms\""||model[0]=="!\"as\"";
    const bool computeLodQuery=lodQueries&&minor>=6&&threadedDerivatives;
    const bool comparisonLodQuery=lodQueries&&minor>=8&&threadedDerivatives;
    bool comparisonDerivativeLayout=false;
    if(doc.get("!dx.resources",names)){
        if(names.size()!=1||!doc.get(names[0],resources)||resources.size()!=4||
            (resources[0]!="null"&&!doc.get(resources[0],srvs))||entry[3]!=names[0])return false;
    }else{
        if((!feedback&&!sparse&&!direct&&!multisample&&!comparisonLodQuery&&!computeLodQuery)||minor<6||entry[3]!="null")return false;
        resources={"null","null","null","null"};
        names={doc.add(resources)};
        doc.set("!dx.resources",names);
        entry[3]=names[0];
    }
    if(resources[3]!="null"&&!doc.get(resources[3],samplers))return false;
    if(resources[2]!="null"&&!doc.get(resources[2],cbvs))return false;
    struct Resource {std::uint32_t kind,space,first,count;std::string samplerType;std::uint32_t feedbackType=0,samples=0,stride=0;bool uav=false;std::string metadataRef;bool comparisonSampler=false;};
    std::map<std::uint64_t,Resource> resourcesById;
    std::map<std::string,std::uint64_t> libraryResources;
    auto libraryResource=[&](const Fields &row,std::uint64_t id,const Resource &resource){
        if(library&&resource.count==1&&row[1].find("* @")!=std::string::npos)
            return libraryResources.emplace(row[1],id).second;
        return true;
    };
    std::uint32_t nextId=0,nextSamplerId=0,borderFlagId=UINT32_MAX,nextCbvId=0;
    for(const auto &ref:cbvs){
        Fields row;std::uint32_t id=0;
        if(!doc.get(ref,row)||row.size()!=8||!value32(row[0],id)||id==UINT32_MAX)return false;
        nextCbvId=std::max(nextCbvId,id+1);
    }
    auto structuredStride=[&](const std::string &properties,Resource &resource){
        if(resource.kind!=12)return true;
        Fields fields;
        if(!doc.get(properties,fields)||fields.size()%2)return false;
        for(std::size_t i=0;i<fields.size();i+=2){
            std::uint32_t tag=0;
            if(!value32(fields[i],tag))return false;
            if(tag==1)return value32(fields[i+1],resource.stride)&&resource.stride;
        }
        return false;
    };
    for(const auto &ref:srvs){
        Fields row;std::uint32_t id=0;Resource resource{};
        if(!doc.get(ref,row)||row.size()!=9||!value32(row[0],id)||id==UINT32_MAX||
            !value32(row[3],resource.space)||resource.space==descriptorMetadataSpace||
            !value32(row[4],resource.first)||!value32(row[5],resource.count)||
            !value32(row[6],resource.kind)||!resource.count)return false;
        if(sparse&&!structuredStride(row[8],resource))return false;
        resource.metadataRef=ref;
        if(!resourcesById.emplace(id,resource).second||!libraryResource(row,id,resource))return false;
        nextId=std::max(nextId,id+1);
    }
    if(feedback||multisample||sparse){
        if(resources[1]!="null"&&!doc.get(resources[1],uavs))return false;
        for(const auto &ref:uavs){
            Fields row;std::uint32_t id=0;Resource resource{};
            if(!doc.get(ref,row)||row.size()!=11||!value32(row[0],id)||
                !value32(row[3],resource.space)||!value32(row[4],resource.first)||
                !value32(row[5],resource.count)||!value32(row[6],resource.kind))return false;
            resource.uav=true;
            if(sparse&&!structuredStride(row[10],resource))return false;
            if(multisample&&(resource.kind==3||resource.kind==8)){
                if(!resourcesById.emplace((1ull<<32)|id,resource).second)return false;
                row[6]="i32 7";doc.set(ref,row);continue;
            }
            if(resource.kind!=17&&resource.kind!=18){
                if(sparse&&!resourcesById.emplace((1ull<<32)|id,resource).second)return false;
                continue;
            }
            if(!feedback)continue;
            Fields properties;
            std::uint32_t tag=0;
            if(!doc.get(row[10],properties)||properties.size()!=2||!value32(properties[0],tag)||
                tag!=2||!value32(properties[1],resource.feedbackType)||resource.feedbackType>1)return false;
            if(!resourcesById.emplace((1ull<<32)|id,resource).second)return false;
            row[1]=resource.kind==17?"%struct.ASB_FeedbackRW2D* undef":"%struct.ASB_FeedbackRW2DArray* undef";
            row[6]=resource.kind==17?"i32 2":"i32 7";
            row[10]=doc.add({"i32 0","i32 5"});
            doc.set(ref,row);
        }
    }
    for(const auto &ref:samplers){
        Fields row;std::uint32_t id=0;Resource resource{};
        if(!doc.get(ref,row)||row.size()!=8||!value32(row[0],id)||
            !value32(row[3],resource.space)||!value32(row[4],resource.first)||
            !value32(row[5],resource.count)||!resource.count)return false;
        resource.kind=14;resource.samplerType=row[1];
        if(library){
            const auto pointer=resource.samplerType.find("* @");
            if(pointer!=std::string::npos)resource.samplerType=resource.samplerType.substr(0,pointer+2)+"undef";
        }
        std::uint32_t samplerKind=0;
        if(!value32(row[6],samplerKind))return false;
        resource.comparisonSampler=samplerKind==1;
        if(id==UINT32_MAX||!resourcesById.emplace((3ull<<32)|id,resource).second||
            !libraryResource(row,(3ull<<32)|id,resource))return false;
        nextSamplerId=std::max(nextSamplerId,id+1);
    }
    struct Binding {Resource resource;std::string index,annotation;};
    std::map<std::string,Binding> handles;
    std::map<std::string,std::uint64_t> libraryValues;
    std::map<std::uint32_t,std::uint32_t> metadataIds,sparseIds,rootMapIds,rootOffsetIds;
    std::set<std::string> declarations;
    struct SampleUse {std::size_t line;unsigned lane;std::string result;};
    std::map<std::size_t,std::vector<SampleUse>> sampleUses;
    std::map<std::size_t,std::vector<std::pair<std::size_t,std::string>>> statusConsumers;
    std::set<std::size_t> opaqueSamples;
    std::map<std::size_t,std::pair<std::size_t,std::string>> blocks;
    std::map<std::pair<std::size_t,std::string>,std::string> finalBlocks;
    std::set<std::size_t> originalPhis;
    struct CompanionBinding {std::uint32_t id,space,first,count;std::string type;};
    std::map<std::pair<std::uint32_t,std::uint32_t>,CompanionBinding> companionIds;
    std::string prefix="asb.mip.";
    while(original.find(prefix)!=std::string_view::npos)prefix+="x";
    std::map<std::string,std::string> libraryGlobals;
    auto libraryGlobal=[&](std::uint32_t cls,std::uint32_t id,const std::string &type){
        const auto name="@"+prefix+"resource."+std::to_string(cls)+"."+std::to_string(id);
        libraryGlobals.emplace(name,type);
        return name;
    };
    auto libraryHandle=[&](auto &emit,std::uint32_t cls,std::uint32_t id,const std::string &element,
        std::uint32_t first,std::uint32_t count,const std::string &index)->std::string{
        if(element.empty()||element.front()!='%'||!count||count==UINT32_MAX)return {};
        const auto intrinsic="@dx.op.createHandleForLib."+element.substr(1);
        const auto type=count==1?element:"["+std::to_string(count)+" x "+element+"]";
        auto pointer=libraryGlobal(cls,id,type);
        if(count>1){
            const auto relative=emit("sub i32 "+index+", "+std::to_string(first));
            pointer=emit("getelementptr inbounds "+type+", "+type+"* "+pointer+", i32 0, i32 "+relative);
        }
        const auto value=emit("load "+element+", "+element+"* "+pointer+", align 4");
        declarations.insert("declare %dx.types.Handle "+intrinsic+"(i32, "+element+")");
        return emit("call %dx.types.Handle "+intrinsic+"(i32 160, "+element+" "+value+")");
    };
    auto companionHandle=[&](auto &emit,std::uint32_t space,std::uint32_t first,std::uint32_t count,
        const std::string &index,const std::string &type,bool nonUniform)->std::string{
        auto id=companionIds.find({space,first});
        if(id==companionIds.end()){
            if(nextSamplerId==UINT32_MAX)return {};
            id=companionIds.emplace(std::make_pair(space,first),CompanionBinding{nextSamplerId++,space,first,count,type}).first;
        }
        if(id->second.count!=count)return {};
        if(library){
            constexpr std::string_view suffix="* undef";
            if(type.size()<=suffix.size()||type.compare(type.size()-suffix.size(),suffix.size(),suffix)!=0)return {};
            return libraryHandle(emit,3,id->second.id,type.substr(0,type.size()-suffix.size()),first,count,index);
        }
        const auto uniform=nonUniform?"true":"false";
        if(minor>=6){
            auto unannotated=emit("call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 "+
                std::to_string(first)+", i32 "+std::to_string(first+count-1)+", i32 "+
                std::to_string(static_cast<std::int32_t>(space))+", i8 3 }, i32 "+index+", i1 "+uniform+")");
            return emit("call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle "+unannotated+
                ", %dx.types.ResourceProperties { i32 14, i32 0 })");
        }
        return emit("call %dx.types.Handle @dx.op.createHandle(i32 57, i8 3, i32 "+
            std::to_string(id->second.id)+", i32 "+index+", i1 "+uniform+")");
    };
    const bool directUnclamped=std::any_of(ranges.begin(),ranges.end(),[](const auto &r){return r.unclampedViewSpace==directDescriptorMetadataBinding;});
    auto borderFlag=[&](auto &emit,unsigned lane=0)->std::string{
        if(borderFlagId==UINT32_MAX){
            if(nextCbvId==UINT32_MAX)return {};
            borderFlagId=nextCbvId++;
        }
        std::string flagHandle;
        if(library)flagHandle=libraryHandle(emit,2,borderFlagId,"%struct.ASB_BorderFlag",0,1,"0");
        else if(minor>=6){
            auto unannotated=emit("call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 0, i32 0, i32 -4, i8 2 }, i32 0, i1 false)");
            flagHandle=emit("call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle "+unannotated+
                ", %dx.types.ResourceProperties { i32 13, i32 4 })");
        }else flagHandle=emit("call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 "+
            std::to_string(borderFlagId)+", i32 0, i1 false)");
        const auto data=emit("call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle "+flagHandle+", i32 0)");
        declarations.insert("declare %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32, %dx.types.Handle, i32)");
        return emit("extractvalue %dx.types.CBufRet.i32 "+data+", "+std::to_string(lane));
    };
    if(sampleLevel||border||feedback||structuredTriple||sampleCounts||sparse||expandedComparison){
        for(std::size_t begin=0;begin<doc.lines.size();++begin){
            if(!begins(trim(doc.lines[begin]),"define "))continue;
            std::size_t end=begin+1;
            while(end<doc.lines.size()&&trim(doc.lines[end])!="}")++end;
            if(end==doc.lines.size())return false;
            std::map<std::string,std::pair<std::size_t,RawCall>,std::less<>> samples;
            std::uint32_t entrySlot=0;
            rawReferences(doc.lines[begin],[&](std::string_view token){
                std::uint32_t id=0;if(token.size()>1&&number(token.substr(1),id)&&id<UINT32_MAX)entrySlot=std::max(entrySlot,id+1);
            });
            std::string block="%"+std::to_string(entrySlot);
            for(std::size_t i=begin+1;i<end;++i){
                auto text=rawCode(doc.lines[i]);
                rawBlockLabel(doc.lines[i],block);
                RawCall call;
                if(rawCall(doc.lines[i],call)&&!call.result.empty()&&
                    (begins(call.name,"@dx.op.sampleLevel.")||(border&&ordinarySample(call))||
                        (expandedComparison&&(begins(call.name,"@dx.op.sampleCmpGrad.")||begins(call.name,"@dx.op.sampleCmpBias.")))||
                        (sampleCounts&&call.name=="@dx.op.getDimensions")||
                        (structuredTriple&&begins(call.name,"@dx.op.bufferLoad.")))){
                    if(!block.empty())blocks.emplace(i,std::make_pair(begin,block));
                    auto name=call.result;
                    samples.emplace(std::move(name),std::make_pair(i,std::move(call)));
                }else if(rawCall(doc.lines[i],call)&&((feedback&&begins(call.name,"@dx.op.writeSamplerFeedback"))||
                    (sparse&&begins(call.type,"%dx.types.ResRet.")))){
                    blocks.emplace(i,std::make_pair(begin,block));
                }else if(!block.empty()&&text.find(" = phi ")!=std::string_view::npos){
                    blocks.emplace(i,std::make_pair(begin,block));
                    originalPhis.insert(i);
                }
            }
            for(std::size_t i=begin+1;i<end&&!samples.empty();++i)
                rawReferences(doc.lines[i],[&](std::string_view token){
                    const auto sample=samples.find(token);
                    if(sample==samples.end()||sample->second.first==i)return;
                    SampleUse use{i,0,{}};
                    if(!rawExtract(doc.lines[i],sample->second.second,use.result,use.lane))
                        opaqueSamples.insert(sample->second.first);
                    else{
                        auto &uses=sampleUses[sample->second.first];
                        if(uses.empty()||uses.back().line!=i)uses.push_back(std::move(use));
                    }
                });
            std::map<std::string,std::pair<std::size_t,std::size_t>,std::less<>> statusResults;
            for(const auto &sample:samples){
                const auto uses=sampleUses.find(sample.second.first);
                if(uses==sampleUses.end())continue;
                for(const auto &use:uses->second)if(use.lane==4)
                    statusResults.emplace(use.result,std::make_pair(sample.second.first,use.line));
            }
            for(std::size_t i=begin+1;i<end&&!statusResults.empty();++i)
                rawReferences(doc.lines[i],[&](std::string_view token){
                    const auto found=statusResults.find(token);
                    if(found==statusResults.end()||i==found->second.second)return;
                    RawCall consumer;std::uint32_t operation=0;
                    if(!rawCall(doc.lines[i],consumer)||consumer.name!="@dx.op.checkAccessFullyMapped.i32"||
                        consumer.type!="i1"||consumer.result.empty()||consumer.args.size()!=2||
                        !value32(consumer.args[0],operation)||operation!=71||consumer.args[1]!="i32 "+std::string(token)){
                        if(!sparse)opaqueSamples.insert(found->second.first);
                        return;
                    }
                    auto &consumers=statusConsumers[found->second.second];
                    if(consumers.empty()||consumers.back().first!=i)consumers.emplace_back(i,consumer.result);
                });
            begin=end;
        }
    }
    auto handle=[](std::string_view arg){
        constexpr std::string_view type="%dx.types.Handle ";
        return begins(arg,type)?std::string(trim(arg.substr(type.size()))):std::string{};
    };
    auto dataFields=[](std::string_view arg,std::string_view type,Fields &fields){
        return begins(arg,type)&&tuple("!"+std::string(trim(arg.substr(type.size()))),fields);
    };
    auto covers=[](std::uint32_t first,std::uint32_t count,std::uint32_t lower,std::uint32_t length){
        return lower>=first&&(count==UINT32_MAX||(length!=UINT32_MAX&&
            std::uint64_t(lower)-first+length<=count));
    };
    auto resourceForBinding=[&](std::uint32_t cls,std::uint32_t space,std::uint32_t lower,
        std::uint32_t upper)->const Resource *{
        if(upper<lower)return nullptr;
        const auto length=upper==UINT32_MAX?UINT32_MAX:upper-lower+1;
        const Resource *found=nullptr;
        for(const auto &item:resourcesById)
            if((item.first>>32)==cls&&item.second.space==space&&covers(item.second.first,item.second.count,lower,length)){
                if(found)return nullptr;
                found=&item.second;
            }
        return found;
    };
    auto findRange=[&](const Binding &binding)->const MipDescriptorRange *{
        const auto &resource=binding.resource;
        const MipDescriptorRange *found=nullptr;
        for(const auto &candidate:ranges){
            const bool covered=covers(candidate.first,candidate.count,resource.first,resource.count)||
                (resource.count==UINT32_MAX&&resource.first>=candidate.first&&
                    (candidate.count==UINT32_MAX||std::uint64_t(resource.first)-candidate.first<candidate.count));
            if(candidate.sampler!=(resource.kind==14)||((!direct||candidate.space!=directDescriptorMetadataBinding)&&
                candidate.uav!=resource.uav)||resource.space!=candidate.space||!covered)continue;
            if(found)return nullptr;
            found=&candidate;
        }
        return found;
    };
    struct MetadataAccess {std::string slot,valid,address,handle;};
    auto access=[&](auto &emit,const Binding &binding,const MipDescriptorRange &range,MetadataAccess &result){
            if(!metadataIds.count(range.table)){
                if(nextId==UINT32_MAX)return false;
                metadataIds.emplace(range.table,nextId++);
            }
            const auto index=binding.index;
            const auto relative=emit("sub i32 "+index+", "+std::to_string(range.first));
            result.slot=emit("add i32 "+relative+", "+std::to_string(range.offset));
            result.valid=emit("icmp uge i32 "+index+", "+std::to_string(range.first));
            if(range.count!=UINT32_MAX){
                auto within=emit("icmp ult i32 "+relative+", "+std::to_string(range.count));
                result.valid=emit("and i1 "+result.valid+", "+within);
            }
            const auto noWrap=emit("icmp uge i32 "+result.slot+", "+relative);
            const auto fits=emit("icmp ult i32 "+result.slot+", "+std::to_string(UINT32_MAX/range.stride+1));
            result.valid=emit("and i1 "+result.valid+", "+noWrap);
            result.valid=emit("and i1 "+result.valid+", "+fits);
            const auto offset=emit("mul i32 "+result.slot+", "+std::to_string(range.stride));
            result.address=emit("select i1 "+result.valid+", i32 "+offset+", i32 -1");
            if(library)result.handle=libraryHandle(emit,0,metadataIds[range.table],"%struct.ByteAddressBuffer",range.table,1,std::to_string(range.table));
            else if(minor>=6){
                auto unannotated=emit("call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 "+
                    std::to_string(range.table)+", i32 "+std::to_string(range.table)+", i32 -3, i8 0 }, i32 "+
                    std::to_string(range.table)+", i1 false)");
                result.handle=emit("call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle "+unannotated+
                    ", %dx.types.ResourceProperties { i32 11, i32 0 })");
            }else result.handle=emit("call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 "+
                std::to_string(metadataIds[range.table])+", i32 "+std::to_string(range.table)+", i1 false)");
            return true;
        };
    auto read=[&](auto &emit,const MetadataAccess &m,const std::string &address,unsigned mask){
            return minor>=2
                ?emit("call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, %dx.types.Handle "+m.handle+
                    ", i32 "+address+", i32 undef, i8 "+std::to_string(mask)+", i32 4)")
                :emit("call %dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32 68, %dx.types.Handle "+m.handle+
                    ", i32 "+address+", i32 undef)");
        };
    auto extract=[&](auto &emit,const std::string &data,unsigned lane){
            return emit("extractvalue %dx.types.ResRet.i32 "+data+", "+std::to_string(lane));
        };
    std::map<std::pair<std::string,std::uint32_t>,std::uint32_t> unclampedViewIds;
    std::vector<Fields> unclampedViewRows;
    auto unclampedHandle=[&](auto &emit,const Binding &binding,const MipDescriptorRange &range)->std::string{
        if(range.unclampedViewSpace==directDescriptorMetadataBinding){
            if(minor<6||binding.annotation.empty())return {};
            const auto baseIndex=borderFlag(emit,1);
            if(baseIndex.empty())return {};
            const auto index=emit("add i32 "+binding.index+", "+baseIndex);
            const auto raw=emit("call %dx.types.Handle @dx.op.createHandleFromHeap(i32 218, i32 "+index+", i1 false, i1 true)");
            return emit("call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle "+raw+", "+binding.annotation+")");
        }
        const auto &resource=binding.resource;
        if(range.unclampedViewSpace==UINT32_MAX||resource.metadataRef.empty())return {};
        const auto key=std::make_pair(resource.metadataRef,range.unclampedViewSpace);
        auto found=unclampedViewIds.find(key);
        if(found==unclampedViewIds.end()){
            Fields row;
            if(nextId==UINT32_MAX||!doc.get(resource.metadataRef,row)||row.size()!=9)return {};
            const auto id=nextId++;
            row[0]="i32 "+std::to_string(id);
            row[2]="!\"ASB_UnclampedView\"";
            row[3]="i32 "+std::to_string(static_cast<std::int32_t>(range.unclampedViewSpace));
            unclampedViewRows.push_back(std::move(row));
            found=unclampedViewIds.emplace(key,id).first;
        }
        if(minor>=6){
            if(binding.annotation.empty())return {};
            const auto last=resource.count==UINT32_MAX?UINT32_MAX:resource.first+resource.count-1;
            const auto raw=emit("call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 "+
                std::to_string(resource.first)+", i32 "+std::to_string(last)+", i32 "+
                std::to_string(static_cast<std::int32_t>(range.unclampedViewSpace))+", i8 0 }, i32 "+binding.index+", i1 true)");
            return emit("call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle "+raw+", "+binding.annotation+")");
        }
        return emit("call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 "+
            std::to_string(found->second)+", i32 "+binding.index+", i1 true)");
    };
    struct SamplingState {
        std::string filter,bias,minLod,maxLod,valid="true";
    };
    auto samplingState=[&](auto &emit,const Binding &binding,const MipDescriptorRange *range,SamplingState &state){
        if(range){
            if(range->stride!=sizeof(DescriptorFeedbackSamplerMetadata))return false;
            MetadataAccess sm;
            if(!access(emit,binding,*range,sm))return false;
            const auto offset=emit("add i32 "+sm.address+", 24");
            const auto address=emit("select i1 "+sm.valid+", i32 "+offset+", i32 -1");
            const auto packed=read(emit,sm,address,15);
            state.filter=extract(emit,packed,0);
            state.bias=emit("bitcast i32 "+extract(emit,packed,1)+" to float");
            state.minLod=emit("bitcast i32 "+extract(emit,packed,2)+" to float");
            state.maxLod=emit("bitcast i32 "+extract(emit,packed,3)+" to float");
            state.valid=sm.valid;
        }else{
            std::uint32_t reg=0;
            if(!feedbackSamplers||!number(binding.index,reg))return false;
            const auto key=(std::uint64_t(binding.resource.space)<<32)|reg;
            const auto found=std::find_if(feedbackSamplers->begin(),feedbackSamplers->end(),
                [&](const auto &v){return v.binding==key;});
            if(found==feedbackSamplers->end())return false;
            auto constant=[&](float value){
                std::uint32_t bits=0;std::memcpy(&bits,&value,sizeof(bits));
                return emit("bitcast i32 "+std::to_string(bits)+" to float");
            };
            state.filter=std::to_string(found->filterAddress);
            state.bias=constant(found->bias);state.minLod=constant(found->minLOD);state.maxLod=constant(found->maxLOD);
        }
        return true;
    };
    struct FilterFootprint {
        std::array<std::string,2> direction;
        std::string tapCount,firstMip,highMip,mipCount,linear,filterCount,tapStride,total,sampleLod,rawLod,fixedLod;
    };
    const std::string sparseZero="0.000000e+00",sparseOne="1.000000e+00",sparseHalf="5.000000e-01";
    auto filterFootprint=[&](auto &emit,const SamplingState &sampler,const std::array<std::string,2> &dimensions,
        const std::array<std::string,2> &dx,const std::array<std::string,2> &dy,const std::string &levels,
        const std::string &explicitLod,const std::string &extraBias,const std::string &clamp,
        const std::string &resourceMin,bool minMap,bool gatherStatus,bool comparisonLevelZero,bool comparisonPrecision=false){
        auto op=[&](std::string_view name,std::string_view type,const std::string &a,const std::string &b){
            return emit(std::string(name)+" "+std::string(type)+" "+a+", "+b);
        };
        auto select=[&](const std::string &cond,std::string_view type,const std::string &a,const std::string &b){
            return emit("select i1 "+cond+", "+std::string(type)+" "+a+", "+std::string(type)+" "+b);
        };
        auto fi=[&](const std::string &x){return emit("uitofp i32 "+x+" to float");};
        auto uf=[&](const std::string &x){return emit("fptoui float "+x+" to i32");};
        auto unary=[&](unsigned code,const std::string &x){
            return emit("call float @dx.op.unary.f32(i32 "+std::to_string(code)+", float "+x+")");
        };
        auto binary=[&](unsigned code,const std::string &a,const std::string &b){
            return emit("call float @dx.op.binary.f32(i32 "+std::to_string(code)+", float "+a+", float "+b+")");
        };
        auto fclamp=[&](const std::string &x,const std::string &lo,const std::string &hi){return binary(36,binary(35,x,lo),hi);};
        auto imin=[&](const std::string &a,const std::string &b){return select(op("icmp ult","i32",a,b),"i32",a,b);};
        auto imax=[&](const std::string &a,const std::string &b){return select(op("icmp ugt","i32",a,b),"i32",a,b);};
        auto testBit=[&](const std::string &value,unsigned bit){return op("icmp ne","i32",op("and","i32",value,std::to_string(bit)),"0");};
        FilterFootprint f;
        if(gatherStatus){
            f={{sparseZero,sparseZero},"1","0","0","1","true","4","4","4",sparseZero,sparseZero,sparseZero};
        }else{
            const auto anisotropic=testBit(sampler.filter,64);
            const auto maxAniso=imax("1",op("and","i32",op("lshr","i32",sampler.filter,"15"),"31"));
            const auto mipLinear=testBit(sampler.filter,1);
            const auto footprint=samplingFootprint2D(emit,dx,dy,{fi(dimensions[0]),fi(dimensions[1])},fi(maxAniso));
            f.direction=footprint.direction;
            const auto majorLength=footprint.majorLength,anisotropicLod=footprint.minorLength;
            const auto epsilon=emit("bitcast i32 931135488 to float");
            f.tapCount=select(anisotropic,"i32",uf(unary(28,footprint.tapRatio)),"1");
            std::string ideal=explicitLod;
            if(ideal.empty()){
                const auto length=select(anisotropic,"float",anisotropicLod,majorLength);
                ideal=unary(23,comparisonPrecision?length:binary(35,length,epsilon));
                f.rawLod=ideal;
                ideal=op("fadd","float",ideal,sampler.bias);
                if(!extraBias.empty())ideal=op("fadd","float",ideal,extraBias);
            }
            const auto maxLevel=op("sub","i32",levels,"1");
            if(!explicitLod.empty())f.rawLod=explicitLod;
            auto actual=comparisonLevelZero?sparseZero:comparisonPrecision?
                binary(35,sampler.minLod,binary(36,sampler.maxLod,ideal)):fclamp(ideal,sampler.minLod,sampler.maxLod);
            if(!clamp.empty())actual=binary(35,actual,clamp);
            if(!resourceMin.empty()&&!comparisonLevelZero)actual=binary(35,actual,resourceMin);
            f.sampleLod=actual;
            const auto roundedLod=op("fmul","float",unary(26,op("fmul","float",actual,"2.560000e+02")),"3.906250e-03");
            f.linear=op("or","i1",anisotropic,
                select(op("fcmp ogt","float",comparisonPrecision?roundedLod:actual,sparseZero),"i1",testBit(sampler.filter,16),testBit(sampler.filter,4)));
            const auto idealLevel=fclamp(ideal,sparseZero,fi(maxLevel));
            const auto fixed=fclamp(roundedLod,sparseZero,fi(maxLevel));
            f.fixedLod=fixed;
            auto linearLod=fixed;
            if(!comparisonPrecision&&!clamp.empty()){
                const auto bounded=fclamp(actual,sparseZero,fi(maxLevel));
                const auto bits=emit("bitcast float "+bounded+" to i32");
                const auto halfLsb=op("and","i32",op("lshr","i32",bits,"13"),"1");
                const auto rounded=op("add","i32",bits,op("add","i32",halfLsb,"4095"));
                const auto halfLod=emit("bitcast i32 "+op("and","i32",rounded,"-8192")+" to float");
                linearLod=op("fmul","float",unary(27,op("fmul","float",halfLod,"6.400000e+01")),"1.562500e-02");
            }
            const auto low=uf(unary(27,linearLod));
            f.highMip=imin(uf(unary(28,linearLod)),maxLevel);
            const auto nearest=imin(uf(unary(27,op("fadd","float",fixed,sparseHalf))),maxLevel);
            f.firstMip=minMap?uf(unary(27,idealLevel)):select(mipLinear,"i32",low,nearest);
            f.mipCount=minMap?"1":select(op("and","i1",mipLinear,op("icmp ne","i32",low,f.highMip)),"i32","2","1");
            f.filterCount=select(f.linear,"i32","4","1");
            f.tapStride=op("mul","i32",f.tapCount,f.filterCount);
            f.total=op("mul","i32",f.tapStride,f.mipCount);
        }
        declarations.insert("declare float @dx.op.unary.f32(i32, float)");
        declarations.insert("declare float @dx.op.binary.f32(i32, float, float)");
        declarations.insert("declare i1 @dx.op.isSpecialFloat.f32(i32, float)");
        return f;
    };
    struct CubeFaceProjection {
        std::string face,major;
        std::array<std::string,2> numerator,uv;
    };
    auto cubeAxes=[&](auto &emit,const std::string &face,const std::array<std::string,3> &v){
        auto neg=[&](const std::string &x){return emit("fsub float -0.000000e+00, "+x);};
        auto choose=[&](unsigned i,const std::string &a,const std::string &b){
            return emit("select i1 "+emit("icmp eq i32 "+face+", "+std::to_string(i))+", float "+a+", float "+b);
        };
        const auto nx=neg(v[0]),ny=neg(v[1]),nz=neg(v[2]);
        return std::array<std::string,3>{
            choose(0,nz,choose(1,v[2],choose(5,nx,v[0]))),
            choose(2,v[2],choose(3,nz,ny)),
            choose(0,v[0],choose(1,nx,choose(2,v[1],choose(3,ny,choose(4,v[2],nz)))))};
    };
    auto cubeProjection=[&](auto &emit,const std::array<std::string,3> &v,const std::string &knownFace=std::string{}){
        CubeFaceProjection c;
        if(knownFace.empty()){
            std::array<std::string,3> magnitude;
            for(unsigned i=0;i<3;++i)magnitude[i]=emit("call float @dx.op.unary.f32(i32 6, float "+v[i]+")");
            const auto z=emit("and i1 "+emit("fcmp oge float "+magnitude[2]+", "+magnitude[1])+", "+
                emit("fcmp oge float "+magnitude[2]+", "+magnitude[0]));
            const auto y=emit("fcmp oge float "+magnitude[1]+", "+magnitude[0]);
            const auto axis=emit("select i1 "+z+", i32 4, i32 "+emit("select i1 "+y+", i32 2, i32 0"));
            const auto selected=emit("select i1 "+z+", float "+v[2]+", float "+
                emit("select i1 "+y+", float "+v[1]+", float "+v[0]));
            c.face=emit("add i32 "+axis+", "+emit("zext i1 "+emit("fcmp olt float "+selected+", "+sparseZero)+" to i32"));
        }else c.face=knownFace;
        const auto axes=cubeAxes(emit,c.face,v);
        c.numerator={axes[0],axes[1]};
        c.major=emit("select i1 "+emit("fcmp ogt float "+axes[2]+", "+sparseZero)+", float "+axes[2]+", float "+sparseOne);
        for(unsigned q=0;q<2;++q)c.uv[q]=emit("fadd float "+emit("fmul float "+
            emit("fdiv float "+axes[q]+", "+c.major)+", "+sparseHalf)+", "+sparseHalf);
        declarations.insert("declare float @dx.op.unary.f32(i32, float)");
        return c;
    };
    auto cubeVector=[&](auto &emit,const std::string &face,const std::string &u,const std::string &v,const std::string &major=std::string{}){
        auto neg=[&](const std::string &x){return emit("fsub float -0.000000e+00, "+x);};
        auto choose=[&](unsigned i,const std::string &a,const std::string &b){
            return emit("select i1 "+emit("icmp eq i32 "+face+", "+std::to_string(i))+", float "+a+", float "+b);
        };
        const auto nu=neg(u),nv=neg(v);
        const auto &axis=major.empty()?sparseOne:major;
        const auto negative=major.empty()?std::string("-1.000000e+00"):neg(major);
        return std::array<std::string,3>{
            choose(0,axis,choose(1,negative,choose(5,nu,u))),
            choose(2,axis,choose(3,negative,nv)),
            choose(0,nu,choose(1,u,choose(2,v,choose(3,nv,choose(4,axis,negative)))))};
    };
    auto samplingGradients=[&](auto &emit,const Fields &args,std::uint32_t opcode,std::uint32_t kind,
        std::array<std::string,2> &uv,std::array<std::string,2> &dx,std::array<std::string,2> &dy,
        CubeFaceProjection &cubeState){
        const bool cube=kind==5||kind==9,oneD=kind==1||kind==6;
        const auto count=opcode==254?18u:opcode==81?7u:opcode==60?11u:opcode==63?17u:opcode==61||opcode==64?12u:13u;
        if(args.size()!=count||
            !(kind==1||kind==2||kind==5||kind==6||kind==7||kind==9||(opcode==81&&kind==4))||
            (opcode==254&&kind==9))return false;
        const auto farg=[&](std::size_t i){return args[i].substr(6);};
        const auto unary=[&](unsigned op,const std::string &value){
            return emit("call float @dx.op.unary.f32(i32 "+std::to_string(op)+", float "+value+")");
        };
        uv={farg(3),oneD?sparseHalf:farg(4)};
        if(cube){
            cubeState=cubeProjection(emit,{farg(3),farg(4),farg(5)});uv=cubeState.uv;
            std::array<std::string,3> gx,gy;
            for(unsigned i=0;i<3;++i){
                gx[i]=opcode==254?farg(11+i):opcode==63?farg(10+i):unary(83,farg(3+i));
                gy[i]=opcode==254?farg(14+i):opcode==63?farg(13+i):unary(84,farg(3+i));
            }
            const auto x=cubeAxes(emit,cubeState.face,gx),y=cubeAxes(emit,cubeState.face,gy);
            const auto square=emit("fmul float "+cubeState.major+", "+cubeState.major);
            auto transform=[&](const std::array<std::string,3> &g,unsigned i){
                const auto a=emit("fmul float "+cubeState.major+", "+g[i]);
                const auto b=emit("fmul float "+cubeState.numerator[i]+", "+g[2]);
                return emit("fmul float "+emit("fdiv float "+emit("fsub float "+a+", "+b)+", "+square)+", "+sparseHalf);
            };
            for(unsigned i=0;i<2;++i){dx[i]=transform(x,i);dy[i]=transform(y,i);}
        }else{
            dx[0]=opcode==254?farg(11):unary(83,uv[0]);
            dy[0]=opcode==254?farg(14):unary(84,uv[0]);
            dx[1]=oneD?sparseZero:opcode==254?farg(12):unary(83,uv[1]);
            dy[1]=oneD?sparseZero:opcode==254?farg(15):unary(84,uv[1]);
        }
        declarations.insert("declare float @dx.op.unary.f32(i32, float)");
        return true;
    };
    auto comparisonClamp=[&](auto &emit,const Fields &args,std::uint32_t opcode){
        const auto &arg=args[opcode==254?17:opcode==64?11:12];
        if(arg=="float undef")return std::string{};
        const auto clamp=arg.substr(6);
        const auto enabled=emit("fcmp one float "+clamp+", "+sparseZero);
        return emit("select i1 "+enabled+", float "+clamp+", float 0xFFF0000000000000");
    };
    auto comparisonBias=[&](auto &emit,const Fields &args,std::uint32_t opcode){
        if(opcode!=255)return std::string{};
        const auto low=emit("call float @dx.op.binary.f32(i32 35, "+args[11]+", float -1.600000e+01)");
        return emit("call float @dx.op.binary.f32(i32 36, float "+low+", float 0x402FFAE140000000)");
    };
    struct FilterTap {
        std::string mip,valid="true",face,weight;
        std::array<std::string,2> coordinate,extent;
    };
    auto filterTap=[&](auto &emit,const SamplingState &sampler,const FilterFootprint &f,
        const std::array<std::string,2> &dimensions,const std::array<std::string,2> &uv,
        const std::array<std::string,2> &offset,
        const std::string &iterator,bool allCorners,const std::string &cubeFace=std::string{},bool weighted=false){
        auto op=[&](std::string_view name,std::string_view type,const std::string &a,const std::string &b){
            return emit(std::string(name)+" "+std::string(type)+" "+a+", "+b);
        };
        auto select=[&](const std::string &cond,std::string_view type,const std::string &a,const std::string &b){
            return emit("select i1 "+cond+", "+std::string(type)+" "+a+", "+std::string(type)+" "+b);
        };
        auto fi=[&](const std::string &x){return emit("uitofp i32 "+x+" to float");};
        auto unary=[&](unsigned code,const std::string &x){
            return emit("call float @dx.op.unary.f32(i32 "+std::to_string(code)+", float "+x+")");
        };
        auto binary=[&](unsigned code,const std::string &a,const std::string &b){
            return emit("call float @dx.op.binary.f32(i32 "+std::to_string(code)+", float "+a+", float "+b+")");
        };
        auto fclamp=[&](const std::string &x,const std::string &lo,const std::string &hi){return binary(36,binary(35,x,lo),hi);};
        auto imin=[&](const std::string &a,const std::string &b){return select(op("icmp ult","i32",a,b),"i32",a,b);};
        FilterTap t;
        std::string missingWeight,outside;
        t.mip=select(op("icmp eq","i32",op("udiv","i32",iterator,f.tapStride),"0"),"i32",f.firstMip,f.highMip);
        const auto tap=op("udiv","i32",op("urem","i32",iterator,f.tapStride),f.filterCount);
        const auto corner=op("urem","i32",iterator,f.filterCount);
        const auto distance=op("fsub","float",op("fdiv","float",op("fadd","float",fi(tap),sparseHalf),fi(f.tapCount)),sparseHalf);
        std::array<std::string,2> tapUV;
        for(unsigned q=0;q<2;++q){
            const auto &direction=f.direction[q];
            tapUV[q]=op("fadd","float",uv[q],op("fmul","float",distance,direction));
        }
        if(!cubeFace.empty()){
            const auto u=op("fsub","float",op("fmul","float",tapUV[0],"2.000000e+00"),sparseOne);
            const auto v=op("fsub","float",op("fmul","float",tapUV[1],"2.000000e+00"),sparseOne);
            const auto projected=cubeProjection(emit,cubeVector(emit,cubeFace,u,v));
            tapUV=projected.uv;t.face=projected.face;
        }
        for(unsigned q=0;q<2;++q){
            const auto extent=select(op("icmp ult","i32",dimensions[q],"1"),"i32","1",dimensions[q]);
            const auto levelExtent=op("lshr","i32",extent,t.mip);
            const auto size=select(op("icmp ult","i32",levelExtent,"1"),"i32","1",levelExtent);
            t.extent[q]=size;
            const auto sizef=fi(size);
            const auto coord=tapUV[q];
            const auto mode=op("and","i32",op("lshr","i32",sampler.filter,q?"12":"9"),"7");
            const auto wrap=op("icmp eq","i32",mode,"1"),mirror=op("icmp eq","i32",mode,"2");
            const auto borderMode=op("icmp eq","i32",mode,"4"),mirrorOnce=op("icmp eq","i32",mode,"5");
            const auto fractional=unary(22,coord);
            const auto period=op("fmul","float",coord,sparseHalf);
            const auto mirroredPeriod=op("fmul","float",op("fsub","float",period,unary(29,period)),"2.000000e+00");
            const auto reduced=fclamp(coord,"-3.400000e+01","3.400000e+01");
            const auto normalized=cubeFace.empty()?select(wrap,"float",fractional,select(mirror,"float",mirroredPeriod,reduced)):coord;
            const auto scaled=op("fmul","float",normalized,sizef);
            const auto rounded=op("fmul","float",unary(26,op("fmul","float",scaled,"2.560000e+02")),"3.906250e-03");
            const auto centered=op("fsub","float",rounded,select(f.linear,"float",sparseHalf,sparseZero));
            const auto floor=unary(27,centered);
            const auto texel=emit("fptosi float "+floor+" to i32");
            const auto cornerOffset=op("and","i32",q?op("lshr","i32",corner,"1"):corner,"1");
            const auto position=op("add","i32",op("add","i32",texel,cornerOffset),offset[q]);
            const auto within=op("icmp ult","i32",position,size);
            const auto reflectedOnce=select(op("icmp slt","i32",position,"0"),"i32",op("sub","i32","-1",position),position);
            const auto clampPosition=select(mirrorOnce,"i32",reflectedOnce,position);
            const auto safeClamp=select(op("icmp slt","i32",clampPosition,"0"),"i32","0",imin(clampPosition,op("sub","i32",size,"1")));
            const auto modulo=op("srem","i32",position,size);
            const auto wrapped=select(op("icmp slt","i32",modulo,"0"),"i32",op("add","i32",modulo,size),modulo);
            const auto doubleSize=op("shl","i32",size,"1");
            const auto mirrorModulo=op("srem","i32",position,doubleSize);
            const auto mirrorPeriod=select(op("icmp slt","i32",mirrorModulo,"0"),"i32",op("add","i32",mirrorModulo,doubleSize),mirrorModulo);
            const auto reflected=select(op("icmp ult","i32",mirrorPeriod,size),"i32",mirrorPeriod,
                op("sub","i32",op("sub","i32",doubleSize,"1"),mirrorPeriod));
            t.coordinate[q]=cubeFace.empty()?select(wrap,"i32",wrapped,select(mirror,"i32",reflected,safeClamp)):select(f.linear,"i32",position,safeClamp);
            if(cubeFace.empty())t.valid=op("and","i1",t.valid,op("or","i1",op("xor","i1",borderMode,"true"),within));
            if(!allCorners){
                const auto fraction=op("fsub","float",centered,floor);
                const auto lower=op("icmp eq","i32",cornerOffset,"0");
                if(weighted){
                    const auto weight=select(lower,"float",op("fsub","float",sparseOne,fraction),fraction);
                    t.weight=q?op("fmul","float",t.weight,weight):weight;
                    if(!cubeFace.empty()){
                        const auto low=op("icmp slt","i32",texel,"0");
                        const auto high=op("icmp sge","i32",op("add","i32",texel,"1"),size);
                        const auto spill=select(low,"float",op("fsub","float",sparseOne,fraction),
                            select(high,"float",fraction,sparseZero));
                        missingWeight=q?op("fmul","float",missingWeight,spill):spill;
                        const auto beyond=op("xor","i1",within,"true");
                        outside=q?op("and","i1",outside,beyond):beyond;
                    }
                }
                const auto contributes=op("or","i1",lower,op("fcmp ogt","float",fraction,sparseZero));
                t.valid=op("and","i1",t.valid,contributes);
            }
        }
        if(!missingWeight.empty()){
            const auto share=op("fdiv","float",missingWeight,"3.000000e+00");
            t.weight=select(outside,"float",sparseZero,op("fadd","float",t.weight,share));
        }
        return t;
    };
    auto projectLoadMip=[&](auto &emit,const std::string &minimum,const std::string &count,const std::string &mip){
        const auto present=emit("icmp ne i32 "+count+", 0");
        const auto last=emit("sub i32 "+count+", 1");
        const auto maximum=emit("uitofp i32 "+last+" to float");
        const auto empty=emit("and i1 "+present+", "+emit("fcmp ogt float "+minimum+", "+maximum));
        const auto safe=emit("select i1 "+empty+", float 0.000000e+00, float "+minimum);
        const auto floor=emit("fptosi float "+safe+" to i32");
        const auto excluded=emit("icmp slt i32 "+mip+", "+floor);
        const auto invalid=emit("or i1 "+empty+", "+emit("and i1 "+present+", "+excluded));
        return emit("select i1 "+invalid+", i32 -1, i32 "+mip);
    };
    struct SparseLoadUse {RawCall operation;unsigned components=0;std::vector<std::size_t> status;};
    std::map<std::size_t,SparseLoadUse> sparseLoads;
    if(sparse){
        for(std::size_t begin=0;begin<doc.lines.size();++begin){
            if(!begins(trim(doc.lines[begin]),"define "))continue;
            std::size_t end=begin+1;
            std::map<std::string,std::size_t,std::less<>> results;
            while(end<doc.lines.size()&&trim(doc.lines[end])!="}"){
                RawCall call;
                if(rawCall(doc.lines[end],call)&&begins(call.type,"%dx.types.ResRet.")&&!call.result.empty()){
                    auto name=call.result;
                    sparseLoads.emplace(end,SparseLoadUse{std::move(call),0,{}});
                    results.emplace(std::move(name),end);
                }
                ++end;
            }
            if(end==doc.lines.size())return false;
            std::set<std::string> statusValues;
            for(std::size_t i=begin+1;i<end;++i)
                rawReferences(doc.lines[i],[&](std::string_view token){
                    const auto found=results.find(token);
                    if(found==results.end()||found->second==i)return;
                    auto &use=sparseLoads.at(found->second);
                    std::string result;unsigned lane=0;
                    if(rawExtract(doc.lines[i],use.operation,result,lane)){
                        if(lane==4){
                            if(use.status.empty()||use.status.back()!=i)use.status.push_back(i);
                            statusValues.emplace(result);
                        }else use.components|=1u<<lane;
                    }
                });
            std::map<std::string,Fields> statusFlow;
            for(std::size_t i=begin+1;i<end;++i){
                const auto code=rawCode(doc.lines[i]);const auto eq=code.find(" = ");
                if(eq==std::string_view::npos)continue;
                const auto result=std::string(trim(code.substr(0,eq)));const auto rhs=trim(code.substr(eq+3));
                Fields operands,dependencies;
                if(begins(rhs,"or i32 ")){
                    if(!tuple("!{"+std::string(rhs.substr(7))+"}",operands)||operands.size()!=2)continue;
                    for(const auto &operand:operands)if(operand!="0")dependencies.push_back(operand);
                }else if(begins(rhs,"select i1 ")){
                    if(!tuple("!{"+std::string(rhs.substr(10))+"}",operands)||operands.size()!=3||
                        !begins(operands[1],"i32 ")||!begins(operands[2],"i32 "))continue;
                    dependencies={operands[1].substr(4),operands[2].substr(4)};
                }else if(begins(rhs,"phi i32 ")){
                    if(!tuple("!{"+std::string(rhs.substr(8))+"}",operands))continue;
                    for(const auto &operand:operands){
                        const auto row=trim(operand);Fields pair;
                        if(row.size()<2||row.front()!='['||row.back()!=']'||
                            !tuple("!{"+std::string(row.substr(1,row.size()-2))+"}",pair)||pair.size()!=2){dependencies.clear();break;}
                        dependencies.push_back(pair[0]);
                    }
                }
                if(!dependencies.empty()&&std::all_of(dependencies.begin(),dependencies.end(),[](const auto &v){return begins(v,"%");}))
                    statusFlow.emplace(result,std::move(dependencies));
            }
            bool changed=true;
            while(changed){
                changed=false;
                for(auto it=statusFlow.begin();it!=statusFlow.end();){
                    if(std::any_of(it->second.begin(),it->second.end(),[&](const auto &v){return !statusValues.count(v)&&!statusFlow.count(v);})){
                        it=statusFlow.erase(it);changed=true;
                    }else ++it;
                }
            }
            for(std::size_t i=begin+1;i<end;++i){
                RawCall check;
                if(rawCall(doc.lines[i],check)&&check.name=="@dx.op.checkAccessFullyMapped.i32"&&
                    (check.args.size()!=2||!begins(check.args[1],"i32 ")||
                        (!statusValues.count(check.args[1].substr(4))&&!statusFlow.count(check.args[1].substr(4)))))return false;
            }
            begin=end;
        }
        for(auto it=sparseLoads.begin();it!=sparseLoads.end();){
            if(it->second.status.empty())it=sparseLoads.erase(it);
            else ++it;
        }
        if(sparseLoads.empty())return false;
    }
    std::map<std::size_t,std::string> sparseStatusLines;
    std::map<std::string,std::array<std::string,4>> multisampleDimensions;
    std::map<std::string,std::pair<std::string,std::string>> tripleDimensions;
    std::size_t serial=0;
    for(std::size_t lineIndex=0;lineIndex<doc.lines.size();++lineIndex){
        auto &line=doc.lines[lineIndex];
        auto text=rawCode(line);
        if(begins(text,"define ")||text=="}"){handles.clear();libraryValues.clear();multisampleDimensions.clear();tripleDimensions.clear();continue;}
        if(library){
            const auto load=text.find(" = load ");
            if(load!=std::string_view::npos){
                Fields fields;
                if(tuple("!{"+std::string(text.substr(load+8))+"}",fields)&&fields.size()>=2){
                    const auto resource=libraryResources.find(fields[1]);
                    if(resource!=libraryResources.end())libraryValues.emplace(std::string(text.substr(0,load)),resource->second);
                }
            }
        }
        if(structuredTriple&&!tripleDimensions.empty()){
            constexpr std::string_view extractOp=" = extractvalue %dx.types.Dimensions ";
            const auto at=text.find(extractOp);
            if(at!=std::string_view::npos){
                const auto arguments=trim(text.substr(at+extractOp.size()));
                const auto comma=arguments.find(',');
                if(comma!=std::string_view::npos&&trim(arguments.substr(comma+1))=="0"){
                    const auto found=tripleDimensions.find(std::string(trim(arguments.substr(0,comma))));
                    if(found!=tripleDimensions.end()){
                        const auto normal="%"+prefix+std::to_string(serial++)+".nativeDimension";
                        line="  "+normal+std::string(text.substr(at))+"\n  "+std::string(text.substr(0,at))+
                            " = select i1 "+found->second.first+", i32 "+found->second.second+", i32 "+normal;
                        continue;
                    }
                }
            }
        }
        if(multisample&&!multisampleDimensions.empty()){
            constexpr std::string_view extractOp=" = extractvalue %dx.types.Dimensions ";
            const auto at=text.find(extractOp);
            if(at!=std::string_view::npos){
                const auto arguments=trim(text.substr(at+extractOp.size()));
                const auto comma=arguments.find(',');
                if(comma!=std::string_view::npos){
                    auto found=multisampleDimensions.find(std::string(trim(arguments.substr(0,comma))));
                    std::uint32_t lane=0;
                    if(found!=multisampleDimensions.end()){
                        if(!value32("i32 "+std::string(trim(arguments.substr(comma+1))),lane)||lane>=4)return false;
                        const auto &value=found->second[lane];
                        line="  "+std::string(text.substr(0,at))+" = select i1 true, i32 "+value+", i32 "+value;
                        continue;
                    }
                }
            }
        }
        RawCall call;std::uint32_t opcode=0;
        if(!rawCall(line,call,library)||call.args.empty()||!value32(call.args[0],opcode))continue;
        auto &args=call.args;
        if(library&&opcode==160&&args.size()==2&&
            (begins(call.name,"@dx.op.createHandleForLib.")||begins(call.name,"@\"dx.op.createHandleForLib."))){
            const auto at=args[1].rfind(' ');
            if(at!=std::string::npos){
                const auto binding=libraryValues.find(args[1].substr(at+1));
                if(binding!=libraryValues.end()){
                    const auto &resource=resourcesById.at(binding->second);
                    handles.emplace(call.result,Binding{resource,std::to_string(resource.first)});
                }
            }
            continue;
        }
        if(opcode==57&&call.name=="@dx.op.createHandle"&&args.size()==5){
            std::uint32_t cls=0,id=0;
            if(value8(args[1],cls)&&value32(args[2],id)&&begins(args[3],"i32 ")){
                auto resource=resourcesById.find((std::uint64_t(cls)<<32)|id);
                if(resource!=resourcesById.end())handles.emplace(call.result,Binding{resource->second,args[3].substr(4)});
            }
            continue;
        }
        if(opcode==217&&call.name=="@dx.op.createHandleFromBinding"&&args.size()==4){
            Fields fields;std::uint32_t lower=0,upper=0,space=0,cls=0;
            const bool zeroBinding=(feedback||sparse||direct||sampleLevel||multisample||sampleCounts||structuredTriple||expandedComparison||comparisonLodQuery||computeLodQuery)&&args[1]=="%dx.types.ResBind zeroinitializer";
            if((zeroBinding||(dataFields(args[1],"%dx.types.ResBind ",fields)&&fields.size()==4&&
                value32(fields[0],lower)&&value32(fields[1],upper)&&value32(fields[2],space)&&
                value8(fields[3],cls)))&&begins(args[2],"i32 ")){
                if(auto resource=resourceForBinding(cls,space,lower,upper))
                    handles.emplace(call.result,Binding{*resource,args[2].substr(4)});
            }
            continue;
        }
        if(direct&&opcode==218&&call.name=="@dx.op.createHandleFromHeap"&&args.size()==4&&begins(args[1],"i32 ")){
            const bool samplerHeap=args[2]=="i1 true";
            Resource resource{samplerHeap?14u:0u,directDescriptorMetadataBinding,0,UINT32_MAX,samplerHeap?directSamplerType+"* undef":std::string{}};
            handles.emplace(call.result,Binding{resource,args[1].substr(4)});
            continue;
        }
        if(opcode==216&&call.name=="@dx.op.annotateHandle"&&args.size()==3){
            auto it=handles.find(handle(args[1]));
            if(it!=handles.end()){
                auto binding=it->second;
                binding.annotation=args[2];
                Fields properties;
                std::uint32_t bits=0,typed=0;
                if((direct&&binding.resource.space==directDescriptorMetadataBinding)||(feedback&&(binding.resource.kind==17||binding.resource.kind==18))||
                    (multisample&&binding.resource.uav&&(binding.resource.kind==3||binding.resource.kind==8))){
                    if(!dataFields(args[2],"%dx.types.ResourceProperties ",properties)||properties.size()!=2||
                        !value32(properties[0],bits)||!value32(properties[1],typed))return false;
                    if(binding.resource.space==directDescriptorMetadataBinding){
                        binding.resource.kind=bits&255u;
                        binding.resource.uav=(bits&4096u)!=0;
                        binding.resource.comparisonSampler=binding.resource.kind==14&&(bits&32768u)!=0;
                        if(sparse&&binding.resource.kind==12)binding.resource.stride=typed;
                        if(binding.resource.kind==17||binding.resource.kind==18){
                            if(typed>1)return false;
                            binding.resource.feedbackType=typed;
                        }
                    }
                    if(feedback&&(binding.resource.kind==17||binding.resource.kind==18))
                        line="  "+call.result+" = call %dx.types.Handle @dx.op.annotateHandle(i32 216, "+args[1]+
                            ", %dx.types.ResourceProperties { i32 "+std::to_string((bits&~255u)|(binding.resource.kind==17?2u:7u))+
                            ", i32 261 })";
                    if(multisample&&binding.resource.uav&&(binding.resource.kind==3||binding.resource.kind==8)){
                        binding.resource.samples=typed>>16;
                        if(!binding.resource.samples||(binding.resource.samples&(binding.resource.samples-1)))return false;
                        line="  "+call.result+" = call %dx.types.Handle @dx.op.annotateHandle(i32 216, "+args[1]+
                            ", %dx.types.ResourceProperties { i32 "+std::to_string((bits&~255u)|7u)+
                            ", i32 "+std::to_string(typed&65535u)+" })";
                    }
                }
                handles.emplace(call.result,std::move(binding));
            }
            continue;
        }
        if(sparse&&opcode==71&&call.name=="@dx.op.checkAccessFullyMapped.i32"&&args.size()==2&&begins(args[1],"i32 ")){
            line="  "+call.result+" = icmp eq "+args[1]+", 0";
            continue;
        }
        std::string statusPrelude;
        if(const auto status=sparseLoads.find(lineIndex);status!=sparseLoads.end()){
            const auto bound=args.size()>1?handles.find(handle(args[1])):handles.end();
            if(bound==handles.end())return false;
            const auto &binding=bound->second;
            const auto kind=binding.resource.kind;
            const auto *range=findRange(binding);
            const bool buffer=opcode==68||opcode==139;
            const bool texture=opcode==66;
            const bool comparison=opcode==254||opcode==255;
            const bool sample=(opcode>=60&&opcode<=65)||opcode==224||comparison;
            const bool gatherStatus=opcode==73||opcode==74||opcode==223;
            if(!buffer&&!texture&&!sample&&!gatherStatus)return false;
            if(kind==1||kind==4||kind==6){
                for(const auto at:status->second.status){
                    std::string result;unsigned lane=0;
                    if(!rawExtract(doc.lines[at],call,result,lane)||lane!=4)return false;
                    sparseStatusLines.emplace(at,"  "+result+" = or i32 0, 0");
                }
                ++serial;
            }else{
            if(!range||!range->sparse||range->stride!=sizeof(DescriptorSparseViewMetadata))return false;
            const auto stem="%"+prefix+std::to_string(serial++)+".residency.";
            std::string projection;
            unsigned n=0;
            auto emit=[&](std::string rhs){
                const auto name=stem+std::to_string(n++);
                projection+="  "+name+" = "+rhs+"\n";
                return name;
            };
            auto op=[&](std::string_view name,std::string_view type,const std::string &a,const std::string &b){
                return emit(std::string(name)+" "+std::string(type)+" "+a+", "+b);
            };
            auto select=[&](const std::string &condition,std::string_view type,const std::string &yes,const std::string &no){
                return emit("select i1 "+condition+", "+std::string(type)+" "+yes+", "+std::string(type)+" "+no);
            };
            auto u64=[&](const std::string &a){return emit("zext i32 "+a+" to i64");};
            auto u32=[&](const std::string &a){return emit("trunc i64 "+a+" to i32");};
            const bool rootDescriptor=range->root;
            std::string view,base,tail,hasMap,rootFirstByte;
            MetadataAccess map;
            std::string rootPredecessor,rootActive,rootJoin;
            if(rootDescriptor){
                if(!buffer||(kind!=11&&kind!=12)||!blocks.count(lineIndex))return false;
                if(!rootMapIds.count(range->table)){
                    if(nextId==UINT32_MAX||nextCbvId==UINT32_MAX)return false;
                    rootMapIds.emplace(range->table,nextId++);
                    rootOffsetIds.emplace(range->table,nextCbvId++);
                }
                const auto reg=std::to_string(range->table);
                std::string cbv;
                if(minor>=6){
                    auto unc=emit("call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 "+reg+
                        ", i32 "+reg+", i32 -7, i8 2 }, i32 "+reg+", i1 false)");
                    cbv=emit("call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle "+unc+
                        ", %dx.types.ResourceProperties { i32 13, i32 8 })");
                    unc=emit("call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 "+reg+
                        ", i32 "+reg+", i32 -7, i8 0 }, i32 "+reg+", i1 false)");
                    map.handle=emit("call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle "+unc+
                        ", %dx.types.ResourceProperties { i32 11, i32 0 })");
                }else{
                    cbv=emit("call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 "+
                        std::to_string(rootOffsetIds.at(range->table))+", i32 "+reg+", i1 false)");
                    map.handle=emit("call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 "+
                        std::to_string(rootMapIds.at(range->table))+", i32 "+reg+", i1 false)");
                }
                declarations.insert("declare %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32, %dx.types.Handle, i32)");
                const auto values=emit("call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle "+cbv+", i32 0)");
                const auto low=emit("extractvalue %dx.types.CBufRet.i32 "+values+", 0");
                const auto high=emit("extractvalue %dx.types.CBufRet.i32 "+values+", 1");
                rootFirstByte=op("or","i64",u64(low),op("shl","i64",u64(high),"32"));
                hasMap=op("icmp ne","i64",rootFirstByte,"-1");
                const auto src=blocks.at(lineIndex);
                const auto prior=finalBlocks.find(src);
                rootPredecessor=prior==finalBlocks.end()?src.second:prior->second;
                rootActive=stem+"root.active";rootJoin=stem+"root.join";
                projection+="  br i1 "+hasMap+", label "+rootActive+", label "+rootJoin+"\n"+rootActive.substr(1)+":\n";
            }else{
                MetadataAccess metadata;
                if(!access(emit,binding,*range,metadata))return false;
                auto readField=[&](std::uint32_t fieldOffset,unsigned mask){
                    const auto address=select(metadata.valid,"i32",op("add","i32",metadata.address,std::to_string(fieldOffset)),"-1");
                    return read(emit,metadata,address,mask);
                };
                view=readField(0,15);base=readField(16,15);tail=readField(32,3);
                const auto mapFlags=extract(emit,tail,1);
                hasMap=op("icmp ne","i32",op("and","i32",mapFlags,std::to_string(SparseViewResidentMap)),"0");
                if(!sparseIds.count(range->table)){
                    if(nextId==UINT32_MAX)return false;
                    sparseIds.emplace(range->table,nextId++);
                }
                const auto reg=range->table*sparseCompanionRange;
                const auto inHeap=op("and","i1",metadata.valid,op("icmp ult","i32",metadata.slot,std::to_string(sparseCompanionRange)));
                const auto index=op("add","i32",select(inHeap,"i32",metadata.slot,"0"),std::to_string(reg));
                if(minor>=6){
                    auto unc=emit("call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 "+
                        std::to_string(reg)+", i32 "+std::to_string(reg+sparseCompanionRange-1)+", i32 -6, i8 0 }, i32 "+index+", i1 true)");
                    map.handle=emit("call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle "+unc+
                        ", %dx.types.ResourceProperties { i32 11, i32 0 })");
                }else map.handle=emit("call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 "+
                    std::to_string(sparseIds[range->table])+", i32 "+index+", i1 true)");
            }
            const auto tileCount=extract(emit,read(emit,map,std::to_string(offsetof(SparseResidencyHeader,tileCount)),1),0);
            auto tileMissing=[&](const std::string &tile,const std::string &active){
                const auto valid=op("and","i1",active,op("icmp ult","i64",tile,u64(tileCount)));
                const auto i=u32(tile);
                const auto address=op("add","i32",op("and","i32",i,"-4"),std::to_string(sizeof(SparseResidencyHeader)));
                const auto word=extract(emit,read(emit,map,select(valid,"i32",address,"-1"),1),0);
                const auto shift=op("shl","i32",op("and","i32",i,"3"),"3");
                const auto missing=op("icmp eq","i32",op("and","i32",op("lshr","i32",word,shift),"255"),"0");
                return op("and","i1",active,op("or","i1",op("xor","i1",valid,"true"),missing));
            };
            auto textureTileMissing=[&](const std::string &level,const std::string &firstSlice,const std::string &slice,
                const std::string &x,const std::string &y,const std::string &active){
                const auto shape=read(emit,map,"0",15);
                const auto firstPacked=extract(emit,shape,3);
                const auto packed=op("icmp uge","i32",level,firstPacked);
                const auto nativeLevel=select(packed,"i32",firstPacked,level);
                const auto levelAddress=op("add","i32",op("mul","i32",nativeLevel,"16"),std::to_string(offsetof(SparseResidencyHeader,levels)));
                const auto row=read(emit,map,select(active,"i32",levelAddress,"-1"),15);
                const auto shapeX=extract(emit,shape,0),shapeY=extract(emit,shape,1);
                const auto tx=op("udiv","i32",x,select(active,"i32",shapeX,"1"));
                const auto ty=op("udiv","i32",y,select(active,"i32",shapeY,"1"));
                const auto perSlice=extract(emit,read(emit,map,std::to_string(offsetof(SparseResidencyHeader,tilesPerSlice)),1),0);
                const auto tile=op("add","i32",op("mul","i32",op("add","i32",firstSlice,slice),perSlice),
                    op("add","i32",extract(emit,row,0),select(packed,"i32","0",op("add","i32",op("mul","i32",ty,extract(emit,row,1)),tx))));
                return tileMissing(u64(tile),active);
            };
            std::string missing="false";
            auto dimensions=[&](const std::string &mip){
                declarations.insert("declare %dx.types.Dimensions @dx.op.getDimensions(i32, %dx.types.Handle, i32)");
                return emit("call %dx.types.Dimensions @dx.op.getDimensions(i32 72, "+args[1]+", i32 "+mip+")");
            };
            auto dim=[&](const std::string &dims,unsigned lane){
                return emit("extractvalue %dx.types.Dimensions "+dims+", "+std::to_string(lane));
            };
            if(buffer){
                if((kind!=10&&kind!=11&&kind!=12)||args.size()!=(opcode==139?6u:4u)||!begins(args[2],"i32 "))return false;
                if(rootDescriptor&&kind==12&&!binding.resource.stride)return false;
                const auto stride=rootDescriptor?std::to_string(kind==11?1:binding.resource.stride):extract(emit,base,2);
                const auto first=rootDescriptor?rootFirstByte:
                    op("or","i64",u64(extract(emit,base,0)),op("shl","i64",u64(extract(emit,base,1)),"32"));
                const auto coordinate=args[2].substr(4);
                const auto count=rootDescriptor?std::string{}:dim(dimensions("undef"),0);
                const auto logical=kind==11?u64(coordinate):op("mul","i64",u64(coordinate),u64(stride));
                const auto offset=kind==12&&args[3]!="i32 undef"?u64(args[3].substr(4)):"0";
                const auto start=op("add","i64",first,op("add","i64",logical,offset));
                auto active=rootDescriptor?std::string("true"):op("and","i1",hasMap,op("icmp ult","i32",coordinate,count));
                if(kind==10){
                    const auto end=op("add","i64",start,op("sub","i64",u64(stride),"1"));
                    missing=op("or","i1",tileMissing(op("lshr","i64",start,"16"),active),
                        tileMissing(op("lshr","i64",end,"16"),active));
                }else{
                    unsigned mask=status->second.components;
                    std::uint32_t explicitMask=0;
                    if(opcode==139){if(!value8(args[4],explicitMask)||!explicitMask||explicitMask>15)return false;mask=explicitMask;}
                    if(!mask)return false;
                    const unsigned bytes=call.type.compare(call.type.size()-2,2,"16")==0?2u:call.type.compare(call.type.size()-2,2,"64")==0?8u:4u;
                    for(unsigned lane=0;lane<4;++lane)if(mask&(1u<<lane)){
                        const auto begin=op("add","i64",start,std::to_string(lane*bytes));
                        const auto end=op("add","i64",begin,std::to_string(bytes-1));
                        const auto relativeEnd=op("add","i64",offset,std::to_string(lane*bytes+bytes));
                        const auto within=kind==12?op("icmp ule","i64",relativeEnd,u64(stride)):
                            rootDescriptor?std::string("true"):op("icmp ule","i64",op("add","i64",logical,relativeEnd),u64(count));
                        const auto accessActive=op("and","i1",active,within);
                        missing=op("or","i1",missing,tileMissing(op("lshr","i64",begin,"16"),accessActive));
                        missing=op("or","i1",missing,tileMissing(op("lshr","i64",end,"16"),accessActive));
                    }
                }
            }else if(texture){
                if(kind!=2&&kind!=3&&kind!=7&&kind!=8)return false;
                if(args.size()!=9)return false;
                const bool array=kind==7||kind==8,ms=kind==3||kind==8;
                const auto levelCount=extract(emit,view,1);
                auto mip=std::string("0"),active=hasMap;
                if(!binding.resource.uav&&!ms){
                    if(!begins(args[2],"i32 ")||args[2]=="i32 undef")return false;
                    const auto minLod=emit("bitcast i32 "+extract(emit,view,0)+" to float");
                    mip=projectLoadMip(emit,minLod,levelCount,args[2].substr(4));
                    args[2]="i32 "+mip;
                    active=op("and","i1",active,op("icmp ult","i32",mip,levelCount));
                }
                const auto dims=dimensions(ms?"undef":binding.resource.uav?"0":select(active,"i32",mip,"0"));
                const auto firstMip=extract(emit,base,3),firstSlice=extract(emit,tail,0);
                const auto level=op("add","i32",firstMip,mip);
                const auto x=op("add","i32",args[3].substr(4),args[6]=="i32 undef"?"0":args[6].substr(4));
                const auto y=op("add","i32",args[4].substr(4),args[7]=="i32 undef"?"0":args[7].substr(4));
                const auto slice=array?args[5].substr(4):"0";
                active=op("and","i1",active,op("and","i1",op("icmp ult","i32",x,dim(dims,0)),op("icmp ult","i32",y,dim(dims,1))));
                if(array)active=op("and","i1",active,op("icmp ult","i32",slice,dim(dims,2)));
                if(ms)active=op("and","i1",active,op("icmp ult","i32",args[2].substr(4),dim(dims,3)));
                missing=textureTileMissing(level,firstSlice,slice,x,y,active);
            }else{
                if((kind!=2&&kind!=7&&kind!=5&&kind!=9)||binding.resource.uav||!blocks.count(lineIndex))return false;
                const bool cube=kind==5||kind==9,array=kind==7||kind==9,explicitLevel=opcode==62||opcode==65||opcode==224;
                const auto expected=opcode==254?18u:opcode==255?13u:opcode==224?12u:
                    opcode==60||opcode==62||opcode==65?11u:opcode==61||opcode==64?12u:
                    opcode==63?17u:opcode==74?11u:10u;
                if(args.size()!=expected)return false;
                const auto sampler=handles.find(handle(args[2]));
                if(sampler==handles.end()||sampler->second.resource.kind!=14)return false;
                SamplingState state;
                if(!samplingState(emit,sampler->second,findRange(sampler->second),state))return false;
                auto farg=[&](std::size_t at){return args[at].substr(6);};
                auto unary=[&](unsigned code,const std::string &v){
                    return emit("call float @dx.op.unary.f32(i32 "+std::to_string(code)+", float "+v+")");
                };
                auto binary=[&](unsigned code,const std::string &a,const std::string &b){
                    return emit("call float @dx.op.binary.f32(i32 "+std::to_string(code)+", float "+a+", float "+b+")");
                };
                auto uv=std::array<std::string,2>{farg(3),farg(4)};
                CubeFaceProjection cubeState;
                if(cube&&!comparison&&(explicitLevel||gatherStatus)){cubeState=cubeProjection(emit,{farg(3),farg(4),farg(5)});uv=cubeState.uv;}
                const auto dims=dimensions("0");
                const auto extents=std::array<std::string,2>{dim(dims,0),dim(dims,1)};
                const auto levels=dim(dims,3);
                const auto firstMip=extract(emit,base,3),firstSlice=extract(emit,tail,0);
                const auto resourceMin=emit("bitcast i32 "+extract(emit,view,0)+" to float");
                auto active=op("and","i1",hasMap,op("and","i1",state.valid,op("icmp ne","i32",levels,"0")));
                const auto maxLevel=emit("uitofp i32 "+op("sub","i32",levels,"1")+" to float");
                const auto floorMin=unary(27,resourceMin);
                active=op("and","i1",active,op("fcmp ole","float",gatherStatus||opcode==65?floorMin:resourceMin,gatherStatus||opcode==65?sparseZero:maxLevel));
                std::array<std::string,2> dx{sparseZero,sparseZero},dy{sparseZero,sparseZero};
                if(comparison||(cube&&!explicitLevel&&!gatherStatus)){
                    if(!samplingGradients(emit,args,opcode,kind,uv,dx,dy,cubeState))return false;
                }else if(!explicitLevel&&!gatherStatus){
                    if(opcode==63){dx={farg(10),farg(11)};dy={farg(13),farg(14)};}
                    else{
                        dx={unary(83,uv[0]),unary(83,uv[1])};
                        dy={unary(84,uv[0]),unary(84,uv[1])};
                    }
                }
                auto slice=std::string("0");
                if(array){
                    const auto maxSlice=emit("uitofp i32 "+op("sub","i32",dim(dims,2),"1")+" to float");
                    const auto clamped=binary(36,binary(35,unary(26,farg(cube?6:5)),sparseZero),maxSlice);
                    slice=emit("fptoui float "+clamped+" to i32");
                    if(cube)slice=op("mul","i32",slice,"6");
                }
                const auto clampIndex=opcode==60?10u:opcode==61||opcode==64?11u:opcode==63?16u:UINT32_MAX;
                const auto clamp=comparison?comparisonClamp(emit,args,opcode):
                    clampIndex!=UINT32_MAX&&farg(clampIndex)!="undef"?farg(clampIndex):"";
                if(comparison){
                    if(!clamp.empty())active=op("and","i1",active,op("fcmp ole","float",clamp,
                        binary(36,binary(35,state.minLod,state.maxLod),maxLevel)));
                }
                const auto src=blocks.at(lineIndex);
                const auto prior=finalBlocks.find(src);
                const auto predecessor=prior==finalBlocks.end()?src.second:prior->second;
                const auto from=stem+"start",loop=stem+"loop",join=stem+"join",iterator=stem+"iterator",next=stem+"next";
                const auto accumulated=stem+"accumulated",updated=stem+"updated";
                projection+="  br i1 "+active+", label "+from+", label "+join+"\n"+from.substr(1)+":\n";
                const auto footprint=filterFootprint(emit,state,extents,dx,dy,levels,opcode==62?farg(10):opcode==65?sparseZero:
                    opcode==224?farg(11):"",comparison?comparisonBias(emit,args,opcode):opcode==61?farg(10):"",
                    clamp,resourceMin,false,gatherStatus,opcode==65,comparison);
                projection+="  br label "+loop+"\n"+loop.substr(1)+":\n";
                projection+="  "+iterator+" = phi i32 [ 0, "+from+" ], [ "+next+", "+loop+" ]\n";
                projection+="  "+accumulated+" = phi i1 [ false, "+from+" ], [ "+updated+", "+loop+" ]\n";
                const auto tap=filterTap(emit,state,footprint,extents,uv,
                    {args[7]=="i32 undef"?"0":args[7].substr(4),args[8]=="i32 undef"?"0":args[8].substr(4)},
                    iterator,gatherStatus,cube?cubeState.face:"");
                const auto level=op("add","i32",firstMip,tap.mip);
                std::string unmapped;
                if(!cube)unmapped=textureTileMissing(level,firstSlice,slice,tap.coordinate[0],tap.coordinate[1],tap.valid);
                else{
                    std::array<std::string,2> outside,clamped,normalized,edge;
                    for(unsigned q=0;q<2;++q){
                        const auto negative=op("icmp slt","i32",tap.coordinate[q],"0");
                        outside[q]=op("and","i1",footprint.linear,op("icmp uge","i32",tap.coordinate[q],tap.extent[q]));
                        const auto last=op("sub","i32",tap.extent[q],"1");
                        clamped[q]=select(negative,"i32","0",select(op("icmp ult","i32",tap.coordinate[q],tap.extent[q]),"i32",tap.coordinate[q],last));
                        const auto center=op("fadd","float",emit("uitofp i32 "+clamped[q]+" to float"),sparseHalf);
                        normalized[q]=op("fsub","float",op("fmul","float",op("fdiv","float",center,
                            emit("uitofp i32 "+tap.extent[q]+" to float")),"2.000000e+00"),sparseOne);
                        edge[q]=select(negative,"float","-1.000000e+00",sparseOne);
                    }
                    const auto same=op("icmp eq","i1",outside[0],outside[1]);
                    const auto primary=op("and","i1",tap.valid,same);
                    unmapped=textureTileMissing(level,firstSlice,op("add","i32",slice,tap.face),clamped[0],clamped[1],primary);
                    for(unsigned q=0;q<2;++q){
                        auto boundary=normalized,selection=normalized;
                        boundary[q]=edge[q];selection[q]=op("fmul","float",edge[q],"2.000000e+00");
                        const auto neighbor=cubeProjection(emit,cubeVector(emit,tap.face,selection[0],selection[1]));
                        const auto projected=cubeProjection(emit,cubeVector(emit,tap.face,boundary[0],boundary[1]),neighbor.face);
                        std::array<std::string,2> position;
                        for(unsigned d=0;d<2;++d){
                            const auto texel=op("fmul","float",binary(36,binary(35,projected.uv[d],sparseZero),sparseOne),
                                emit("uitofp i32 "+tap.extent[d]+" to float"));
                            const auto ix=emit("fptoui float "+texel+" to i32");
                            const auto last=op("sub","i32",tap.extent[d],"1");
                            position[d]=select(op("icmp ult","i32",ix,tap.extent[d]),"i32",ix,last);
                        }
                        const auto neighborActive=op("and","i1",tap.valid,outside[q]);
                        const auto missingNeighbor=textureTileMissing(level,firstSlice,op("add","i32",slice,neighbor.face),
                            position[0],position[1],neighborActive);
                        unmapped=op("or","i1",unmapped,missingNeighbor);
                    }
                }
                projection+="  "+updated+" = or i1 "+accumulated+", "+unmapped+"\n";
                projection+="  "+next+" = add i32 "+iterator+", 1\n";
                const auto more=op("icmp ult","i32",next,footprint.total);
                projection+="  br i1 "+more+", label "+loop+", label "+join+"\n"+join.substr(1)+":\n";
                missing=emit("phi i1 [ false, "+predecessor+" ], [ "+updated+", "+loop+" ]");
                finalBlocks[src]=join;
            }
            if(rootDescriptor){
                projection+="  br label "+rootJoin+"\n"+rootJoin.substr(1)+":\n";
                missing=emit("phi i1 [ false, "+rootPredecessor+" ], [ "+missing+", "+rootActive+" ]");
                finalBlocks[blocks.at(lineIndex)]=rootJoin;
            }
            const auto value=emit("zext i1 "+missing+" to i32");
            for(const auto at:status->second.status){
                std::string result;unsigned lane=0;
                if(!rawExtract(doc.lines[at],call,result,lane)||lane!=4)return false;
                sparseStatusLines.emplace(at,"  "+result+" = or i32 "+value+", 0");
            }
            line=projection+rawRender(call,args,call.result,true);
            if(texture)continue;
            statusPrelude=std::move(projection);
            if(buffer&&(!structuredTriple||kind!=10))continue;
            }
        }
        if((comparisonLodQuery||computeLodQuery)&&opcode==81&&call.name=="@dx.op.calculateLOD.f32"&&args.size()==7){
            const auto bound=handles.find(handle(args[1])),sampler=handles.find(handle(args[2]));
            if(sampler!=handles.end()&&sampler->second.resource.kind==14&&
                (sampler->second.resource.comparisonSampler?comparisonLodQuery:computeLodQuery&&args[6]=="i1 true")){
                if(bound==handles.end()||bound->second.resource.uav||
                    (args[6]!="i1 true"&&args[6]!="i1 false"))return false;
                const auto samplerRange=findRange(sampler->second);
                if(!sampler->second.resource.comparisonSampler){
                    if(samplerRange&&samplerRange->stride!=sizeof(DescriptorFeedbackSamplerMetadata))continue;
                    if(!samplerRange){
                        std::uint32_t reg=0;
                        if(!feedbackSamplers||!number(sampler->second.index,reg))continue;
                        const auto key=(std::uint64_t(sampler->second.resource.space)<<32)|reg;
                        if(std::none_of(feedbackSamplers->begin(),feedbackSamplers->end(),[&](const auto &v){return v.binding==key;}))continue;
                    }
                }
                comparisonLowered=true;comparisonDerivativeLayout|=threadedDerivatives;
                const auto kind=bound->second.resource.kind;
                const bool oneD=kind==1||kind==6;
                const auto stem="%"+prefix+std::to_string(serial++)+".comparison.lod.";
                std::string replacement;
                unsigned n=0;
                auto emit=[&](std::string rhs){const auto name=stem+std::to_string(n++);replacement+="  "+name+" = "+rhs+"\n";return name;};
                auto op=[&](std::string_view name,std::string_view type,const std::string &x,const std::string &y){
                    return emit(std::string(name)+" "+std::string(type)+" "+x+", "+y);
                };
                auto binary=[&](unsigned code,const std::string &x,const std::string &y){
                    return emit("call float @dx.op.binary.f32(i32 "+std::to_string(code)+", float "+x+", float "+y+")");
                };
                auto unary=[&](unsigned code,const std::string &x){
                    return emit("call float @dx.op.unary.f32(i32 "+std::to_string(code)+", float "+x+")");
                };
                auto select=[&](const std::string &test,std::string_view type,const std::string &yes,const std::string &no){
                    return emit("select i1 "+test+", "+std::string(type)+" "+yes+", "+std::string(type)+" "+no);
                };
                auto fi=[&](const std::string &x){return emit("uitofp i32 "+x+" to float");};
                SamplingState state;
                if(!samplingState(emit,sampler->second,samplerRange,state))return false;
                if(oneD||kind==4)state.filter=op("and","i32",state.filter,"-65");
                const auto dims=emit("call %dx.types.Dimensions @dx.op.getDimensions(i32 72, "+args[1]+", i32 0)");
                const auto dim=[&](unsigned lane){return emit("extractvalue %dx.types.Dimensions "+dims+", "+std::to_string(lane));};
                auto extents=std::array<std::string,2>{dim(0),oneD?"1":dim(1)};
                const auto levels=dim(3);
                std::array<std::string,2> uv,dx,dy;
                CubeFaceProjection cubeState;
                if(!samplingGradients(emit,args,opcode,kind,uv,dx,dy,cubeState))return false;
                if(kind==4){
                    const auto depth=fi(dim(2));
                    std::array<std::string,3> x{op("fmul","float",dx[0],fi(extents[0])),op("fmul","float",dx[1],fi(extents[1])),
                        op("fmul","float",unary(83,args[5].substr(6)),depth)};
                    std::array<std::string,3> y{op("fmul","float",dy[0],fi(extents[0])),op("fmul","float",dy[1],fi(extents[1])),
                        op("fmul","float",unary(84,args[5].substr(6)),depth)};
                    std::string xx=sparseZero,yy=sparseZero,xy=sparseZero;
                    for(unsigned i=0;i<3;++i){
                        xx=op("fadd","float",xx,op("fmul","float",x[i],x[i]));
                        yy=op("fadd","float",yy,op("fmul","float",y[i],y[i]));
                        xy=op("fadd","float",xy,op("fmul","float",x[i],y[i]));
                    }
                    const auto lx=unary(24,xx),safe=select(op("fcmp ogt","float",lx,sparseZero),"float",lx,sparseOne);
                    const auto parallel=op("fdiv","float",xy,safe);
                    const auto perpendicular=unary(24,binary(35,sparseZero,op("fsub","float",yy,op("fmul","float",parallel,parallel))));
                    dx={lx,sparseZero};dy={parallel,perpendicular};extents={"1","1"};
                }
                std::string resourceMin=sparseZero;
                if(const auto *range=findRange(bound->second)){
                    MetadataAccess metadata;
                    if(!access(emit,bound->second,*range,metadata))return false;
                    const auto view=read(emit,metadata,metadata.address,1);
                    resourceMin=select(metadata.valid,"float",emit("bitcast i32 "+extract(emit,view,0)+" to float"),sparseZero);
                }
                const auto safeLevels=select(op("icmp ne","i32",levels,"0"),"i32",levels,"1");
                const auto footprint=filterFootprint(emit,state,extents,dx,dy,safeLevels,"","","",resourceMin,false,false,false,true);
                const auto maxMip=fi(op("sub","i32",safeLevels,"1"));
                auto active=op("and","i1",state.valid,op("icmp ne","i32",levels,"0"));
                auto value=footprint.rawLod;
                if(args[6]=="i1 true"){
                    active=op("and","i1",active,op("fcmp ole","float",resourceMin,maxMip));
                    value=binary(36,maxMip,binary(35,sparseZero,footprint.sampleLod));
                    if(!sampler->second.resource.comparisonSampler)
                        value=select(op("icmp ne","i32",op("and","i32",state.filter,"1"),"0"),
                            "float",value,fi(footprint.firstMip));
                }
                replacement+="  "+call.result+" = select i1 "+active+", float "+value+", float "+sparseZero;
                declarations.insert("declare %dx.types.Dimensions @dx.op.getDimensions(i32, %dx.types.Handle, i32)");
                line=std::move(replacement);
                continue;
            }
        }
        if(expandedComparison&&(opcode==254||opcode==255)){
            if(call.result.empty()||!blocks.count(lineIndex)||opaqueSamples.count(lineIndex)||
                (call.type!="%dx.types.ResRet.f32"&&call.type!="%dx.types.ResRet.f16")||
                args.size()!=(opcode==254?18u:13u))return false;
            const auto bound=handles.find(handle(args[1])),sampler=handles.find(handle(args[2]));
            if(bound==handles.end()||sampler==handles.end()||bound->second.resource.uav||sampler->second.resource.kind!=14)return false;
            const auto kind=bound->second.resource.kind;
            comparisonLowered=true;comparisonDerivativeLayout|=threadedDerivatives&&opcode==255;
            const bool cube=kind==5||kind==9,oneD=kind==1||kind==6,halfResult=call.type=="%dx.types.ResRet.f16";
            const auto stem="%"+prefix+std::to_string(serial++)+".comparison.";
            std::string replacement=std::move(statusPrelude);
            unsigned n=0;
            auto emit=[&](std::string rhs){
                const auto name=stem+std::to_string(n++);
                replacement+="  "+name+" = "+rhs+"\n";return name;
            };
            auto op=[&](std::string_view name,std::string_view type,const std::string &x,const std::string &y){
                return emit(std::string(name)+" "+std::string(type)+" "+x+", "+y);
            };
            auto select=[&](const std::string &test,std::string_view type,const std::string &yes,const std::string &no){
                return emit("select i1 "+test+", "+std::string(type)+" "+yes+", "+std::string(type)+" "+no);
            };
            auto fi=[&](const std::string &x){return emit("uitofp i32 "+x+" to float");};
            auto binary=[&](unsigned code,const std::string &x,const std::string &y){
                return emit("call float @dx.op.binary.f32(i32 "+std::to_string(code)+", float "+x+", float "+y+")");
            };
            SamplingState state;
            if(!samplingState(emit,sampler->second,findRange(sampler->second),state))return false;
            if(oneD)state.filter=op("and","i32",state.filter,"-65");
            const auto dims=emit("call %dx.types.Dimensions @dx.op.getDimensions(i32 72, "+args[1]+", i32 0)");
            const auto dim=[&](unsigned lane){return emit("extractvalue %dx.types.Dimensions "+dims+", "+std::to_string(lane));};
            const std::array<std::string,2> extents{dim(0),oneD?"1":dim(1)};
            const auto levels=dim(3);
            std::string resourceMin=sparseZero;
            if(const auto *range=findRange(bound->second)){
                MetadataAccess metadata;
                if(!access(emit,bound->second,*range,metadata))return false;
                const auto view=read(emit,metadata,metadata.address,1);
                resourceMin=select(metadata.valid,"float",emit("bitcast i32 "+extract(emit,view,0)+" to float"),sparseZero);
            }
            std::array<std::string,2> uv,dx,dy;
            CubeFaceProjection cubeState;
            if(!samplingGradients(emit,args,opcode,kind,uv,dx,dy,cubeState))return false;
            const auto clamp=comparisonClamp(emit,args,opcode);
            const auto maxMip=fi(op("sub","i32",levels,"1"));
            auto active=op("and","i1",state.valid,op("icmp ne","i32",levels,"0"));
            active=op("and","i1",active,op("fcmp ole","float",resourceMin,maxMip));
            if(!clamp.empty())active=op("and","i1",active,op("fcmp ole","float",clamp,
                binary(36,binary(35,state.minLod,state.maxLod),maxMip)));
            const auto src=blocks.at(lineIndex);
            const auto prior=finalBlocks.find(src);
            const auto predecessor=prior==finalBlocks.end()?src.second:prior->second;
            const auto from=stem+"start",loop=stem+"loop",join=stem+"join",iterator=stem+"iterator",next=stem+"next";
            const auto accum=stem+"accum",updated=stem+"updated",done=stem+"done";
            replacement+="  br i1 "+active+", label "+from+", label "+join+"\n"+from.substr(1)+":\n";
            const auto footprint=filterFootprint(emit,state,extents,dx,dy,levels,"",comparisonBias(emit,args,opcode),
                clamp,resourceMin,false,false,false,true);
            const auto count=fi(footprint.tapCount);
            const auto lod=op("fsub","float",footprint.sampleLod,state.bias);
            replacement+="  br label "+loop+"\n"+loop.substr(1)+":\n";
            replacement+="  "+iterator+" = phi i32 [ 0, "+from+" ], [ "+next+", "+loop+" ]\n";
            replacement+="  "+accum+" = phi float [ "+sparseZero+", "+from+" ], [ "+updated+", "+loop+" ]\n";
            const auto distance=op("fsub","float",op("fdiv","float",op("fadd","float",fi(iterator),sparseHalf),count),sparseHalf);
            std::array<std::string,2> tap;
            for(unsigned i=0;i<2;++i)tap[i]=op("fadd","float",uv[i],op("fmul","float",distance,footprint.direction[i]));
            Fields tapArgs(args.begin(),args.begin()+11);
            tapArgs[0]="i32 224";
            if(cube){
                const auto u=op("fsub","float",op("fmul","float",tap[0],"2.000000e+00"),sparseOne);
                const auto v=op("fsub","float",op("fmul","float",tap[1],"2.000000e+00"),sparseOne);
                const auto vector=cubeVector(emit,cubeState.face,u,v);
                for(unsigned i=0;i<3;++i)tapArgs[3+i]="float "+vector[i];
            }else{
                tapArgs[3]="float "+tap[0];
                if(!oneD)tapArgs[4]="float "+tap[1];
            }
            tapArgs.push_back("float "+lod);
            RawCall native=call;
            native.name=halfResult?"@dx.op.sampleCmpLevel.f16":"@dx.op.sampleCmpLevel.f32";
            replacement+=rawRender(native,tapArgs,call.result,false);
            auto value=emit("extractvalue "+call.type+" "+call.result+", 0");
            if(halfResult)value=emit("fpext half "+value+" to float");
            replacement+="  "+updated+" = fadd float "+accum+", "+value+"\n";
            replacement+="  "+next+" = add i32 "+iterator+", 1\n";
            const auto more=op("icmp ult","i32",next,footprint.tapCount);
            replacement+="  br i1 "+more+", label "+loop+", label "+done+"\n"+done.substr(1)+":\n";
            const auto average=op("fdiv","float",updated,count);
            replacement+="  br label "+join+"\n"+join.substr(1)+":\n";
            auto result=emit("phi float [ "+sparseZero+", "+predecessor+" ], [ "+average+", "+done+" ]");
            if(halfResult)result=emit("fptrunc float "+result+" to half");
            const auto uses=sampleUses.find(lineIndex);
            if(uses!=sampleUses.end())for(const auto &use:uses->second){
                if(use.lane==4){if(!sparseStatusLines.count(use.line))return false;continue;}
                if(use.lane>3)return false;
                const std::string type=halfResult?"half":"float";
                doc.lines[use.line]="  "+use.result+" = select i1 true, "+type+" "+result+", "+type+" "+result;
            }
            finalBlocks[src]=join;
            declarations.insert("declare %dx.types.Dimensions @dx.op.getDimensions(i32, %dx.types.Handle, i32)");
            declarations.insert("declare "+call.type+" "+native.name+"(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, float, i32, i32, i32, float, float)");
            line=std::move(replacement);
            continue;
        }
        if((structuredTriple||sampleCounts)&&args.size()>1&&!call.result.empty()){
            const auto bound=handles.find(handle(args[1]));
            if(bound!=handles.end()&&!bound->second.resource.uav){
                const auto kind=bound->second.resource.kind;
                const auto *range=findRange(bound->second);
                const bool dimensions=opcode==72&&call.name=="@dx.op.getDimensions"&&args.size()==3;
                const bool load=opcode==68&&begins(call.name,"@dx.op.bufferLoad.")&&args.size()==4&&begins(args[2],"i32 ");
                const auto uses=sampleUses.find(lineIndex);
                const auto nameSuffix=call.name.substr(call.name.rfind('.')+1);
                const std::string component=nameSuffix=="i32"?"i32":nameSuffix=="f32"?"float":nameSuffix=="i16"?"i16":nameSuffix=="f16"?"half":"";
                const bool sampleCount=sampleCounts&&dimensions&&(kind==3||kind==8)&&range&&extendedViewMetadataStride(range->stride)&&
                    uses!=sampleUses.end()&&std::any_of(uses->second.begin(),uses->second.end(),[](const auto &use){return use.lane==3;});
                if(sampleCount||(kind==10&&range&&range->structuredTriple&&(dimensions||(load&&!component.empty()&&uses!=sampleUses.end()&&
                    !opaqueSamples.count(lineIndex)&&blocks.count(lineIndex))))){
                    const auto base="%"+prefix+std::to_string(serial++)+".";
                    std::string replacement=std::move(statusPrelude);
                    unsigned n=0;
                    auto emit=[&](std::string rhs){
                        const auto name=base+std::to_string(n++);
                        replacement+="  "+name+" = "+rhs+"\n";return name;
                    };
                    MetadataAccess metadata;
                    if(!access(emit,bound->second,*range,metadata))return false;
                    const auto data=read(emit,metadata,metadata.address,15);
                    if(sampleCount){
                        const auto count=emit("lshr i32 "+extract(emit,data,2)+", "+std::to_string(DescriptorViewSampleShift));
                        for(const auto &use:uses->second)if(use.lane==3)
                            doc.lines[use.line]="  "+use.result+" = select i1 "+metadata.valid+", i32 "+count+", i32 0";
                        line=replacement+rawRender(call,args,call.result,true);
                        continue;
                    }
                    const auto triple=emit(std::string(dimensions?"icmp uge i32 ":"icmp eq i32 ")+extract(emit,data,3)+", "+
                        std::to_string(dimensions?DescriptorViewTypedTriple:DescriptorViewStructuredTriple));
                    const auto count=extract(emit,data,1);
                    if(dimensions){
                        replacement+=rawRender(call,args,call.result,true);
                        tripleDimensions[call.result]={triple,count};
                    }else{
                        const auto index=args[2].substr(4);
                        const auto valid=emit("icmp ult i32 "+index+", "+count);
                        const auto first=emit("mul i32 "+index+", 3");
                        const auto end=emit("mul i32 "+count+", 3");
                        const auto safe=emit("select i1 "+valid+", i32 "+first+", i32 "+end);
                        auto nativeArgs=args;
                        nativeArgs[2]="i32 "+emit("select i1 "+triple+", i32 "+safe+", i32 "+index);
                        replacement+=rawRender(call,nativeArgs,call.result,true);
                        bool extra[3]{},status=false;
                        for(const auto &use:uses->second){
                            if(use.lane>4)return false;
                            if(use.lane==1||use.lane==2)extra[use.lane]=true;
                            status|=use.lane==4&&!sparseLoads.count(lineIndex);
                        }
                        if(status)extra[1]=extra[2]=true;
                        if(extra[1]||extra[2]){
                            const auto group=base+"group",normal=base+"normal",join=base+"join";
                            const auto laneValue=[&](const std::string &result,unsigned lane){
                                return emit("extractvalue "+call.type+" "+result+", "+std::to_string(lane));
                            };
                            const auto mapped=[&](const std::string &result){
                                return emit("call i1 @dx.op.checkAccessFullyMapped.i32(i32 71, i32 "+laneValue(result,4)+")");
                            };
                            std::map<unsigned,std::string> normalValues,groupValues,merged;
                            for(unsigned lane=1;lane<3;++lane)if(extra[lane])normalValues[lane]=laneValue(call.result,lane);
                            if(status)normalValues[4]=mapped(call.result);
                            replacement+="  br i1 "+triple+", label "+group+", label "+normal+"\n"+group.substr(1)+":\n";
                            auto groupStatus=status?normalValues[4]:std::string{};
                            for(unsigned lane=1;lane<3;++lane)if(extra[lane]){
                                const auto offset=emit("add i32 "+first+", "+std::to_string(lane));
                                auto groupArgs=args;
                                groupArgs[2]="i32 "+emit("select i1 "+valid+", i32 "+offset+", i32 "+end);
                                const auto groupResult=base+"read."+std::to_string(lane);
                                replacement+=rawRender(call,groupArgs,groupResult,false);
                                groupValues[lane]=laneValue(groupResult,0);
                                if(status)groupStatus=emit("and i1 "+groupStatus+", "+mapped(groupResult));
                            }
                            if(status)groupValues[4]=groupStatus;
                            replacement+="  br label "+join+"\n"+normal.substr(1)+":\n  br label "+join+"\n"+join.substr(1)+":\n";
                            for(const auto &item:normalValues){
                                const auto type=item.first==4?std::string("i1"):component;
                                merged[item.first]=emit("phi "+type+" [ "+item.second+", "+normal+" ], [ "+
                                    groupValues.at(item.first)+", "+group+" ]");
                            }
                            for(const auto &use:uses->second)if(merged.count(use.lane)){
                                const auto &value=merged.at(use.lane);
                                if(use.lane==4){
                                    declarations.insert("declare i1 @dx.op.checkAccessFullyMapped.i32(i32, i32)");
                                    doc.lines[use.line]="  "+use.result+" = select i1 true, i1 "+value+", i1 "+value;
                                    const auto found=statusConsumers.find(use.line);
                                    if(found!=statusConsumers.end())for(const auto &consumer:found->second)
                                        doc.lines[consumer.first]="  "+consumer.second+" = select i1 true, i1 "+use.result+", i1 "+use.result;
                                }else doc.lines[use.line]="  "+use.result+" = select i1 true, "+component+" "+value+", "+component+" "+value;
                            }
                            finalBlocks[blocks.at(lineIndex)]=join;
                        }
                    }
                    line=std::move(replacement);
                    continue;
                }
            }
        }
        if(multisample&&args.size()>1){
            const auto found=handles.find(handle(args[1]));
            if(found!=handles.end()&&found->second.resource.samples){
                const auto &binding=found->second;
                const auto *range=findRange(binding);
                if(!range||!range->multisample||!extendedViewMetadataStride(range->stride))return false;
                const bool array=binding.resource.kind==8;
                const bool load=opcode==66&&begins(call.name,"@dx.op.textureLoad.")&&args.size()==9;
                const bool store=opcode==225&&begins(call.name,"@dx.op.textureStoreSample.")&&args.size()==11;
                const bool dimensions=opcode==72&&call.name=="@dx.op.getDimensions"&&args.size()==3;
                const bool atomic=opcode==78&&begins(call.name,"@dx.op.atomicBinOp.")&&args.size()==7;
                const bool compare=opcode==79&&begins(call.name,"@dx.op.atomicCompareExchange.")&&args.size()==7;
                if(!load&&!store&&!dimensions&&!atomic&&!compare)return false;
                const auto base="%"+prefix+std::to_string(serial++)+".";
                std::string replacement;
                unsigned n=0;
                auto emit=[&](std::string rhs){
                    const auto result=base+std::to_string(n++);
                    replacement+="  "+result+" = "+rhs+"\n";
                    return result;
                };
                auto op=[&](std::string operation,std::string type,const std::string &a,const std::string &b){
                    return emit(operation+" "+type+" "+a+", "+b);
                };
                auto select=[&](const std::string &condition,const std::string &a,const std::string &b){
                    return emit("select i1 "+condition+", i32 "+a+", i32 "+b);
                };
                MetadataAccess metadata;
                if(!access(emit,binding,*range,metadata))return false;
                const auto data=read(emit,metadata,metadata.address,15);
                const auto packed=extract(emit,data,1);
                const auto xShift=op("and","i32",packed,"15");
                const auto yShift=op("and","i32",op("lshr","i32",packed,"4"),"15");
                const auto zShift=op("and","i32",op("lshr","i32",packed,"8"),"15");
                const auto zxShift=op("add","i32",zShift,xShift);
                const auto sum=op("add","i32",zxShift,yShift);
                const auto count=op("shl","i32","1",op("and","i32",sum,"31"));
                auto valid=op("and","i1",metadata.valid,op("icmp ne","i32",op("and","i32",packed,"-2147483648"),"0"));
                valid=op("and","i1",valid,op("icmp ult","i32",sum,"32"));
                valid=op("and","i1",valid,op("icmp eq","i32",count,std::to_string(binding.resource.samples)));
                const std::array<std::string,3> size{extract(emit,data,0),extract(emit,data,2),extract(emit,data,3)};
                const std::array<std::string,3> shifts{xShift,yShift,zShift};
                if(dimensions){
                    replacement+=rawRender(call,args,call.result,true);
                    multisampleDimensions.emplace(call.result,std::array<std::string,4>{
                        select(valid,size[0],"0"),select(valid,size[1],"0"),
                        array?select(valid,size[2],"0"):"undef",select(valid,count,"0")});
                    line=std::move(replacement);continue;
                }
                const unsigned coordinate=load||atomic?3u:2u;
                const auto index=load?args[2].substr(4):store?args[10].substr(4):"0";
                if(!begins(args[coordinate],"i32 ")||!begins(args[coordinate+1],"i32 ")||
                    (array&&!begins(args[coordinate+2],"i32 ")))return false;
                std::array<std::string,3> coords{args[coordinate].substr(4),args[coordinate+1].substr(4),
                    array?args[coordinate+2].substr(4):"0"};
                if(load)for(unsigned i=0;i<2;++i)if(args[6+i]!="i32 undef")
                    coords[i]=op("add","i32",coords[i],args[6+i].substr(4));
                valid=op("and","i1",valid,op("icmp ult","i32",index,count));
                for(unsigned i=0;i<coords.size();++i)
                    valid=op("and","i1",valid,op("icmp ult","i32",coords[i],size[i]));
                const auto layerMask=op("sub","i32",op("shl","i32","1",zShift),"1");
                const auto xMask=op("sub","i32",op("shl","i32","1",xShift),"1");
                const std::array<std::string,3> subSample{
                    op("and","i32",op("lshr","i32",index,zShift),xMask),
                    op("lshr","i32",index,op("and","i32",zxShift,"31")),
                    op("and","i32",index,layerMask)};
                for(unsigned i=0;i<coords.size();++i){
                    const auto projected=op("or","i32",op("shl","i32",coords[i],shifts[i]),subSample[i]);
                    args[coordinate+i]="i32 "+select(valid,projected,"-1");
                }
                if(load){
                    args[2]="i32 undef";
                    args[6]=args[7]=args[8]="i32 undef";
                }else if(store){
                    args[0]="i32 67";args.pop_back();
                    const auto component=args[5].substr(0,args[5].find(' '));
                    call.name="@dx.op.textureStore."+call.name.substr(sizeof("@dx.op.textureStoreSample.")-1);
                    declarations.insert("declare void "+call.name+"(i32, %dx.types.Handle, i32, i32, i32, "+
                        component+", "+component+", "+component+", "+component+", i8)");
                }
                replacement+=rawRender(call,args,call.result,true);
                line=std::move(replacement);continue;
            }
        }
        if(feedback&&opcode>=174&&opcode<=177&&begins(call.name,"@dx.op.writeSamplerFeedback")){
            if(!blocks.count(lineIndex)||args.size()!=(opcode==175?10u:opcode==177?15u:9u))return false;
            const auto target=handles.find(handle(args[1])),sampled=handles.find(handle(args[2])),
                sampler=handles.find(handle(args[3]));
            if(target==handles.end()||sampled==handles.end()||sampler==handles.end()||
                (target->second.resource.kind!=17&&target->second.resource.kind!=18))return false;
            const auto *mapRange=findRange(target->second);
            const auto *samplerRange=findRange(sampler->second);
            if(!mapRange||!extendedViewMetadataStride(mapRange->stride))return false;
            const bool array=target->second.resource.kind==18,minMap=target->second.resource.feedbackType==0;
            if(sampled->second.resource.kind!=(array?7u:2u))return false;
            const auto base="%"+prefix+std::to_string(serial++)+".";
            std::string replacement;
            unsigned n=0;
            auto emit=[&](std::string rhs){
                const auto name=base+std::to_string(n++);
                replacement+="  "+name+" = "+rhs+"\n";
                return name;
            };
            auto farg=[&](std::size_t index){return args[index].substr(6);};
            auto select=[&](const std::string &cond,std::string type,const std::string &a,const std::string &b){
                return emit("select i1 "+cond+", "+type+" "+a+", "+type+" "+b);
            };
            auto op=[&](std::string operation,std::string type,const std::string &a,const std::string &b){
                return emit(operation+" "+type+" "+a+", "+b);
            };
            auto fi=[&](const std::string &x){return emit("uitofp i32 "+x+" to float");};
            auto uf=[&](const std::string &x){return emit("fptoui float "+x+" to i32");};
            const std::string zero="0.000000e+00",one="1.000000e+00",half="5.000000e-01";
            auto constant=[&](float value){
                std::uint32_t bits=0;std::memcpy(&bits,&value,sizeof(bits));
                return emit("bitcast i32 "+std::to_string(bits)+" to float");
            };
            auto unary=[&](unsigned code,const std::string &x){
                return emit("call float @dx.op.unary.f32(i32 "+std::to_string(code)+", float "+x+")");
            };
            auto binary=[&](unsigned code,const std::string &a,const std::string &b){
                return emit("call float @dx.op.binary.f32(i32 "+std::to_string(code)+", float "+a+", float "+b+")");
            };
            auto fclamp=[&](const std::string &x,const std::string &lo,const std::string &hi){
                return binary(36,binary(35,x,lo),hi);
            };
            auto imin=[&](const std::string &a,const std::string &b){
                return select(op("icmp ult","i32",a,b),"i32",a,b);
            };
            auto imax=[&](const std::string &a,const std::string &b){
                return select(op("icmp ugt","i32",a,b),"i32",a,b);
            };
            auto testBit=[&](const std::string &value,unsigned bit){
                return op("icmp ne","i32",op("and","i32",value,std::to_string(bit)),"0");
            };
            MetadataAccess fm;
            if(!access(emit,target->second,*mapRange,fm))return false;
            const auto md=read(emit,fm,fm.address,15);
            const auto mapMips=extract(emit,md,1),regions=extract(emit,md,2),mapFormat=extract(emit,md,3);
            const auto rw=op("and","i32",regions,"65535"),rh=op("lshr","i32",regions,"16");
            std::string filter,bias,minLod,maxLod;
            auto samplerValid=std::string("true");
            if(samplerRange){
                if(samplerRange->stride!=sizeof(DescriptorFeedbackSamplerMetadata))return false;
                MetadataAccess sm;
                if(!access(emit,sampler->second,*samplerRange,sm))return false;
                const auto address=select(sm.valid,"i32",op("add","i32",sm.address,"24"),"-1");
                const auto packed=read(emit,sm,address,15);
                filter=extract(emit,packed,0);
                bias=emit("bitcast i32 "+extract(emit,packed,1)+" to float");
                minLod=emit("bitcast i32 "+extract(emit,packed,2)+" to float");
                maxLod=emit("bitcast i32 "+extract(emit,packed,3)+" to float");
                samplerValid=sm.valid;
            }else{
                std::uint32_t reg=0;
                if(!number(sampler->second.index,reg))return false;
                const auto binding=(std::uint64_t(sampler->second.resource.space)<<32)|reg;
                const auto state=std::find_if(feedbackSamplers->begin(),feedbackSamplers->end(),
                    [&](const auto &v){return v.binding==binding;});
                if(state==feedbackSamplers->end())return false;
                filter=std::to_string(state->filterAddress);
                bias=constant(state->bias);minLod=constant(state->minLOD);maxLod=constant(state->maxLOD);
            }
            const auto dims=emit("call %dx.types.Dimensions @dx.op.getDimensions(i32 72, "+args[2]+", i32 0)");
            std::array<std::string,4> dim;
            for(unsigned q=0;q<4;++q)if(q!=2||array)dim[q]=emit("extractvalue %dx.types.Dimensions "+dims+", "+std::to_string(q));
            const auto levels=imin(mapMips,dim[3]);
            auto valid=op("and","i1",fm.valid,samplerValid);
            valid=op("and","i1",valid,op("icmp ne","i32",levels,"0"));
            valid=op("and","i1",valid,op("icmp eq","i32",mapFormat,minMap?"189":"190"));
            valid=op("and","i1",valid,op("icmp ne","i32",rw,"0"));
            valid=op("and","i1",valid,op("icmp ne","i32",rh,"0"));
            const auto from=base+"start",loop=base+"loop",join=base+"join",iterator=base+"iterator",next=base+"next";
            const auto anisotropic=testBit(filter,64);
            const auto maxAniso=imax("1",op("and","i32",op("lshr","i32",filter,"15"),"31"));
            const auto mipLinear=testBit(filter,1);
            std::array<std::string,2> dx{zero,zero},dy{zero,zero};
            if(opcode==177){dx={farg(8),farg(9)};dy={farg(11),farg(12)};}
            else if(opcode!=176){
                dx={unary(83,farg(4)),unary(83,farg(5))};
                dy={unary(84,farg(4)),unary(84,farg(5))};
            }
            replacement+="  br i1 "+valid+", label "+from+", label "+join+"\n"+from.substr(1)+":\n";
            const auto footprint=samplingFootprint2D(emit,dx,dy,{fi(dim[0]),fi(dim[1])},fi(maxAniso));
            const auto tapCount=select(anisotropic,"i32",uf(unary(28,footprint.tapRatio)),"1");
            std::string ideal;
            if(opcode==176)ideal=farg(8);
            else{
                ideal=unary(23,select(anisotropic,"float",footprint.minorLength,footprint.majorLength));
                ideal=op("fadd","float",ideal,bias);
                if(opcode==175)ideal=op("fadd","float",ideal,farg(8));
            }
            const auto maxLevel=op("sub","i32",levels,"1");
            auto actual=fclamp(ideal,minLod,maxLod);
            const auto clampIndex=opcode==174?8u:opcode==175?9u:opcode==177?14u:UINT32_MAX;
            if(clampIndex!=UINT32_MAX&&farg(clampIndex)!="undef")actual=binary(35,actual,farg(clampIndex));
            const auto linearFilter=op("or","i1",anisotropic,
                select(op("fcmp ogt","float",actual,zero),"i1",testBit(filter,16),testBit(filter,4)));
            actual=fclamp(actual,zero,fi(maxLevel));
            const auto idealLevel=fclamp(ideal,zero,fi(maxLevel));
            const auto fixed=op("fmul","float",unary(26,op("fmul","float",actual,"2.560000e+02")),"3.906250e-03");
            const auto low=uf(unary(27,fixed)),high=imin(uf(unary(28,fixed)),maxLevel);
            const auto nearest=imin(uf(unary(27,op("fadd","float",fixed,half))),maxLevel);
            const auto firstMip=minMap?uf(unary(27,idealLevel)):select(mipLinear,"i32",low,nearest);
            const auto mipCount=minMap?"1":select(op("and","i1",mipLinear,op("icmp ne","i32",low,high)),"i32","2","1");
            const auto filterCount=select(linearFilter,"i32","4","1");
            const auto tapStride=op("mul","i32",tapCount,filterCount);
            const auto total=op("mul","i32",tapStride,mipCount);
            std::string layer="undef";
            if(array)layer=uf(fclamp(unary(26,farg(6)),zero,fi(op("sub","i32",dim[2],"1"))));
            replacement+="  br label "+loop+"\n"+loop.substr(1)+":\n";
            replacement+="  "+iterator+" = phi i32 [ 0, "+from+" ], [ "+next+", "+loop+" ]\n";
            const auto mip=select(op("icmp eq","i32",op("udiv","i32",iterator,tapStride),"0"),"i32",firstMip,high);
            const auto tap=op("udiv","i32",op("urem","i32",iterator,tapStride),filterCount);
            const auto corner=op("urem","i32",iterator,filterCount);
            const auto distance=op("fsub","float",op("fdiv","float",op("fadd","float",fi(tap),half),fi(tapCount)),half);
            std::array<std::string,2> coordinate;
            for(unsigned q=0;q<2;++q){
                const auto extent=imax("1",op("lshr","i32",dim[q],mip));
                const auto extentf=fi(extent);
                const auto direction=footprint.direction[q];
                const auto uv=op("fadd","float",farg(4+q),op("fmul","float",distance,direction));
                const auto address=op("and","i32",op("lshr","i32",filter,q?"12":"9"),"7");
                const auto wrap=op("icmp eq","i32",address,"1");
                const auto normalized=select(wrap,"float",unary(22,uv),fclamp(uv,zero,one));
                const auto scaled=op("fmul","float",normalized,extentf);
                const auto rounded=op("fmul","float",unary(26,op("fmul","float",scaled,"2.560000e+02")),"3.906250e-03");
                const auto texel=emit("fptosi float "+unary(27,op("fsub","float",rounded,
                    select(linearFilter,"float",half,zero)))+" to i32");
                const auto offset=op("and","i32",q?op("lshr","i32",corner,"1"):corner,"1");
                const auto position=op("add","i32",texel,offset);
                const auto clamped=select(op("icmp slt","i32",position,"0"),"i32","0",
                    imin(position,op("sub","i32",extent,"1")));
                const auto wrapped=op("urem","i32",op("add","i32",position,extent),extent);
                coordinate[q]=op("udiv","i32",select(wrap,"i32",wrapped,clamped),q?rh:rw);
            }
            const auto mask=op("shl","i32","1",mip);
            emit("call i32 @dx.op.atomicBinOp.i32(i32 78, "+args[1]+", i32 2, i32 "+coordinate[0]+
                ", i32 "+coordinate[1]+", i32 "+layer+", i32 "+mask+")");
            replacement+="  "+next+" = add i32 "+iterator+", 1\n";
            const auto more=op("icmp ult","i32",next,total);
            replacement+="  br i1 "+more+", label "+loop+", label "+join+"\n"+join.substr(1)+":\n";
            finalBlocks[blocks.at(lineIndex)]=join;
            declarations.insert("declare %dx.types.Dimensions @dx.op.getDimensions(i32, %dx.types.Handle, i32)");
            declarations.insert("declare i1 @dx.op.isSpecialFloat.f32(i32, float)");
            declarations.insert("declare float @dx.op.unary.f32(i32, float)");
            declarations.insert("declare float @dx.op.binary.f32(i32, float, float)");
            declarations.insert("declare i32 @dx.op.atomicBinOp.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32)");
            line=std::move(replacement);
            continue;
        }
        if(call.result.empty())continue;
        const bool load=opcode==66&&begins(call.name,"@dx.op.textureLoad.")&&args.size()==9&&begins(args[2],"i32 ");
        const bool explicitLod=opcode==62&&begins(call.name,"@dx.op.sampleLevel.")&&args.size()==11&&begins(args[10],"float ");
        const bool comparisonZero=opcode==65&&begins(call.name,"@dx.op.sampleCmpLevelZero.")&&args.size()==11&&begins(args[10],"float ");
        const bool comparisonImplicit=opcode==64&&begins(call.name,"@dx.op.sampleCmp.")&&args.size()==12&&begins(args[10],"float ");
        const bool sample=explicitLod||(border&&args.size()>=3&&ordinarySample(call));
        if(!load&&!sample)continue;
        const auto bound=handles.find(handle(args[1]));
        if(bound==handles.end())continue;
        const auto &resource=bound->second.resource;
        if(resource.uav)continue;
        const bool mipResource=resource.kind==1||resource.kind==2||resource.kind==4||resource.kind==6||resource.kind==7;
        const bool sampledTexture=mipResource||resource.kind==5||resource.kind==9;
        const auto *range=(load?mipResource:sampledTexture)?findRange(bound->second):nullptr;
        const Binding *sampleBinding=nullptr;
        const MipDescriptorRange *sampleRange=nullptr;
        bool customBorder=false,clampSample=false,pointReduction=false;
        const FeedbackStaticSampler *packedStatic=nullptr,*staticReduction=nullptr;
        std::string component,loadName;
        if(sample){
            const auto sampler=handles.find(handle(args[2]));
            if(sampler==handles.end()||sampler->second.resource.kind!=14)continue;
            sampleBinding=&sampler->second;
            sampleRange=findRange(*sampleBinding);
            const bool nativeSample=sampleRange&&sampleRange->nativeSampling&&mipResource&&
                (gather(call)||(opcode>=60&&opcode<=65&&args.size()>=11&&
                    std::all_of(args.begin()+7,args.begin()+10,[](const auto &arg){return arg=="i32 undef"||arg=="i32 0";})&&
                    (opcode!=60||!begins(args[10],"float %"))));
            const auto uses=sampleUses.find(lineIndex);
            const bool borderType=call.type=="%dx.types.ResRet.f32"||
                (sampleRange&&sampleRange->packedBorder&&call.type=="%dx.types.ResRet.f16")||
                (minor>=7&&(call.type=="%dx.types.ResRet.i32"||call.type=="%dx.types.ResRet.i16"));
            pointReduction=sampleRange&&sampleRange->pointReduction&&sampledTexture&&range&&
                sampleRange->stride==sizeof(DescriptorFeedbackSamplerMetadata)&&
                (call.type=="%dx.types.ResRet.f32"||call.type=="%dx.types.ResRet.f16")&&!gather(call);
            customBorder=!nativeSample&&sampleRange&&sampleRange->border&&range&&extendedViewMetadataStride(range->stride)&&
                borderType&&uses!=sampleUses.end()&&!uses->second.empty()&&
                !opaqueSamples.count(lineIndex)&&blocks.count(lineIndex)&&
                (pointReduction||std::any_of(uses->second.begin(),uses->second.end(),[](const auto &use){return use.lane<4;}));
            if(!sampleRange){
                std::uint32_t reg=0;
                if(!range||uses==sampleUses.end()||uses->second.empty()||opaqueSamples.count(lineIndex)||
                    !number(sampleBinding->index,reg))continue;
                const auto key=(std::uint64_t(sampleBinding->resource.space)<<32)|reg;
                clampSample=explicitLod&&mipResource&&
                    std::find(unclampedSamplers.begin(),unclampedSamplers.end(),key)!=unclampedSamplers.end();
                if(packedStaticBorder&&extendedViewMetadataStride(range->stride)&&blocks.count(lineIndex)&&
                    (call.type=="%dx.types.ResRet.f32"||call.type=="%dx.types.ResRet.f16")){
                    const auto found=std::find_if(feedbackSamplers->begin(),feedbackSamplers->end(),
                        [&](const auto &value){return value.binding==key&&value.packedStaticRegister!=UINT32_MAX;});
                    if(found!=feedbackSamplers->end()){
                        if(found->aliasFlags&SamplerMetadataPackedOpaqueBlack)packedStatic=&*found;
                        if((found->aliasFlags&SamplerMetadataPointMipReduction)&&sampledTexture&&!gather(call))staticReduction=&*found;
                    }
                }
                if(!clampSample&&!packedStatic&&!staticReduction)continue;
            }else{
                if(!explicitLod&&!customBorder)continue;
                clampSample=!nativeSample&&explicitLod&&mipResource&&range&&uses!=sampleUses.end()&&
                    !uses->second.empty()&&!opaqueSamples.count(lineIndex);
            }
            if(!sampleRange||clampSample||customBorder){
                const auto suffix=call.name.substr(call.name.rfind('.')+1);
                component=suffix=="f32"?"float":suffix=="f16"?"half":suffix=="i32"?"i32":suffix=="i16"?"i16":"";
                if(component.empty()||call.type!="%dx.types.ResRet."+suffix)continue;
                loadName="@dx.op.textureLoad."+suffix;
            }
        }else if(!range)continue;
        const bool cube=(resource.kind==5||resource.kind==9);
        const bool cubeSample=cube&&opcode>=60&&opcode<=65&&customBorder&&pointReduction&&
            range->unclampedViewSpace!=UINT32_MAX&&sampleRange->packedBorder&&companionCount;
        if((comparisonZero||comparisonImplicit)&&(!customBorder||!sampleBinding->resource.comparisonSampler||
            sampleRange->stride!=sizeof(DescriptorFeedbackSamplerMetadata)||
            (!cubeSample&&resource.kind!=1&&resource.kind!=2&&resource.kind!=6&&resource.kind!=7)||
            (call.type!="%dx.types.ResRet.f32"&&call.type!="%dx.types.ResRet.f16")))continue;
        const auto *metadataRange=sampleRange?sampleRange:range;
        const auto base="%"+prefix+std::to_string(serial++)+".";
        std::string replacement=std::move(statusPrelude);
        unsigned n=0;
        auto emit=[&](std::string rhs){
            auto name=base+std::to_string(n++);
            replacement+="  "+name+" = "+rhs+"\n";
            return name;
        };
        MetadataAccess metadata;
        if(!access(emit,sampleRange?*sampleBinding:bound->second,*metadataRange,metadata))return false;
        std::string data,bits;
        if(!sampleRange||explicitLod){
            data=read(emit,metadata,metadata.address,3);
            bits=extract(emit,data,0);
        }
        auto sampleComponent=[&](const std::string &result,unsigned lane){
            const auto value=emit("extractvalue "+call.type+" "+result+", "+std::to_string(lane));
            if(lane!=4)return value;
            declarations.insert("declare i1 @dx.op.checkAccessFullyMapped.i32(i32, i32)");
            return emit("call i1 @dx.op.checkAccessFullyMapped.i32(i32 71, i32 "+value+")");
        };
        auto rewriteStatus=[&](const SampleUse &use,const std::string &value){
            if(sparseStatusLines.count(use.line))return;
            doc.lines[use.line]="  "+use.result+" = select i1 true, i1 "+value+", i1 "+value;
            const auto found=statusConsumers.find(use.line);
            if(found!=statusConsumers.end())for(const auto &consumer:found->second)
                doc.lines[consumer.first]="  "+consumer.second+" = select i1 true, i1 "+use.result+", i1 "+use.result;
        };
        auto mappedBorderColor=[&](const std::array<std::string,4> &color,const std::string &channel,const std::string &type){
            const bool integer=type=="i32";
            auto mapped=color[0];
            for(unsigned k=1;k<4;++k)mapped=emit("select i1 "+emit("icmp eq i32 "+channel+", "+std::to_string(k))+
                ", "+type+" "+color[k]+", "+type+" "+mapped);
            const auto constant=emit("select i1 "+emit("icmp eq i32 "+channel+", 5")+
                ", "+type+" "+(integer?"1":"1.000000e+00")+", "+type+" "+(integer?"0":"0.000000e+00"));
            return emit("select i1 "+emit("icmp ult i32 "+channel+", 4")+", "+type+" "+mapped+", "+type+" "+constant);
        };
        const auto requestedLod=explicitLod?args[10].substr(6):std::string{};
        auto compareDepth=[&](const std::string &function,const std::string &reference,const std::string &color){
            std::string result=emit("icmp eq i32 "+function+", 8");
            constexpr const char *operations[]={"fcmp olt","fcmp oeq","fcmp ole","fcmp ogt","fcmp une","fcmp oge"};
            for(unsigned i=0;i<6;++i){
                const auto match=emit("icmp eq i32 "+function+", "+std::to_string(i+2));
                const auto test=emit(std::string(operations[i])+" float "+reference+", "+color);
                result=emit("or i1 "+result+", "+emit("and i1 "+match+", "+test));
            }
            return emit("uitofp i1 "+result+" to float");
        };
        auto op=[&](std::string_view operation,std::string_view type,const std::string &a,const std::string &b){
            return emit(std::string(operation)+" "+std::string(type)+" "+a+", "+b);
        };
        auto select=[&](const std::string &test,std::string_view type,const std::string &yes,const std::string &no){
            return emit("select i1 "+test+", "+std::string(type)+" "+yes+", "+std::string(type)+" "+no);
        };
        auto unary=[&](unsigned operation,const std::string &a){
            return emit("call float @dx.op.unary.f32(i32 "+std::to_string(operation)+", float "+a+")");
        };
        auto binary=[&](unsigned operation,const std::string &a,const std::string &b){
            return emit("call float @dx.op.binary.f32(i32 "+std::to_string(operation)+", float "+a+", float "+b+")");
        };
        auto axisInterior=[&](const SamplingState &state,unsigned axis,const std::string &extent,
            const std::string &coords,const std::string &linear){
            const auto size=emit("uitofp i32 "+extent+" to float");
            const auto offset=args[7+axis]=="i32 undef"?std::string("0"):args[7+axis].substr(4);
            const auto offsetFloat=emit("sitofp i32 "+offset+" to float");
            const auto scaled=op("fmul","float",coords,size);
            const auto rounded=op("fmul","float",unary(26,op("fmul","float",scaled,"2.560000e+02")),"3.906250e-03");
            const auto centered=select(linear,"float",op("fsub","float",rounded,sparseHalf),scaled);
            const auto floor=unary(27,centered),fraction=op("fsub","float",centered,floor);
            const auto lower=op("fadd","float",floor,offsetFloat),upper=op("fadd","float",lower,sparseOne);
            auto inside=[&](const std::string &coordinate){
                return op("and","i1",op("fcmp oge","float",coordinate,sparseZero),op("fcmp olt","float",coordinate,size));
            };
            const auto first=select(inside(lower),"float",select(linear,"float",op("fsub","float",sparseOne,fraction),sparseOne),sparseZero);
            const auto second=select(op("and","i1",linear,inside(upper)),"float",fraction,sparseZero);
            const auto addressMode=op("and","i32",op("lshr","i32",state.filter,std::to_string(9+axis*3)),"7");
            const auto weight=select(op("icmp eq","i32",addressMode,"4"),"float",op("fadd","float",first,second),sparseOne);
            return weight;
        };
        const bool oneD=resource.kind==1||resource.kind==6;
        const bool planarSample=customBorder&&sampleRange->stride==sizeof(DescriptorFeedbackSamplerMetadata)&&
            (oneD||resource.kind==2||resource.kind==7)&&opcode>=60&&opcode<=65&&
            (component=="float"||component=="half");
        const auto farg=[&](unsigned i){return args[i].substr(6);};
        const auto clampIndex=opcode==60?10u:opcode==61||opcode==64?11u:opcode==63?16u:0u;
        const auto sampleClamp=(planarSample||cubeSample)&&clampIndex&&args[clampIndex]!="float undef"?farg(clampIndex):std::string{};
        std::array<std::string,2> uv,dx{sparseZero,sparseZero},dy=dx;
        CubeFaceProjection projectedCube;
        if(cube&&(cubeSample||staticReduction||(pointReduction&&customBorder))){
            if(comparisonZero||explicitLod){
                projectedCube=cubeProjection(emit,{farg(3),farg(4),farg(5)});
                uv=projectedCube.uv;
            }else{
                if(!samplingGradients(emit,args,opcode,resource.kind,uv,dx,dy,projectedCube))return false;
                comparisonDerivativeLayout|=threadedDerivatives&&opcode!=63;
            }
        }else if(planarSample){
            uv={farg(3),oneD?sparseHalf:farg(4)};
            if(!explicitLod&&!comparisonZero){
                for(unsigned q=0;q<(oneD?1u:2u);++q){
                    dx[q]=opcode==63?farg(10+q):unary(83,uv[q]);
                    dy[q]=opcode==63?farg(13+q):unary(84,uv[q]);
                }
                comparisonDerivativeLayout|=threadedDerivatives&&opcode!=63;
            }
        }
        auto filteredMipSample=[&](std::map<unsigned,std::string> &values,const std::string &function={},
            const std::string &reference={},const std::string &border={},const std::string &samplerFlags={},const std::string &customBorderColor={}){
            const bool array=resource.kind==6||resource.kind==7;
            if((!planarSample&&!cubeSample)||values.empty())return true;
            const auto offset=[&](unsigned q){return args[7+q]=="i32 undef"?std::string("0"):args[7+q].substr(4);};
            const std::array<std::string,2> offsets{offset(0),oneD?"0":offset(1)};
            const bool hasOffset=offsets[0]!="0"||offsets[1]!="0";
            const bool comparison=comparisonZero||comparisonImplicit;
            const bool borderOffset=comparisonImplicit&&hasOffset;
            SamplingState state;
            MetadataAccess view;
            if(!samplingState(emit,*sampleBinding,sampleRange,state)||!access(emit,bound->second,*range,view))return false;
            const auto vm=read(emit,view,view.address,15);
            const auto minimum=emit("bitcast i32 "+extract(emit,vm,0)+" to float");
            const auto levels=extract(emit,vm,1);
            const auto maxMip=emit("uitofp i32 "+emit("sub i32 "+levels+", 1")+" to float");
            const auto addressMask=(7u<<9)|(oneD?0u:7u<<12);
            const auto mask=0x1feu|addressMask|(1u<<20);
            const auto wrap=(1u<<9)|(oneD?0u:1u<<12)|(comparison?0x80u:0u);
            std::string active,reduce,reduceMax;
            if(cubeSample){
                const auto flags=comparison?samplerFlags:extract(emit,read(emit,metadata,metadata.address,1),0);
                active=op("icmp ne","i32",op("and","i32",flags,std::to_string(SamplerMetadataUnclampedMip)),"0");
                if(!comparison){
                    const auto ordinary=op("icmp eq","i32",op("and","i32",state.filter,std::to_string(0x1eau|(1u<<20))),"0");
                    const auto linear=op("icmp ne","i32",op("and","i32",state.filter,"20"),"0");
                    auto unrestricted=op("and","i1",op("fcmp ole","float",state.minLod,sparseZero),op("fcmp oge","float",state.maxLod,maxMip));
                    unrestricted=op("and","i1",unrestricted,op("fcmp oeq","float",state.bias,sparseZero));
                    active=op("and","i1",op("and","i1",ordinary,linear),op("or","i1",active,unrestricted));
                }
                active=op("and","i1",active,op("icmp ult","i32",metadata.slot,std::to_string(companionCount)));
            }else{
                const auto wrappedMask=hasOffset?mask&~0x14u:mask;
                active=op("icmp eq","i32",op("and","i32",state.filter,std::to_string(wrappedMask)),std::to_string(wrap));
                if(!hasOffset){
                    const auto trilinear=op("icmp eq","i32",op("and","i32",state.filter,std::to_string(mask|1u)),std::to_string(wrap|0x15u));
                    active=op("or","i1",active,trilinear);
                }
                if(!comparison){
                    const auto reductionMask=(wrappedMask&~0x80u)|(hasOffset?0u:1u);
                    const auto reduction=op("and","i32",state.filter,std::to_string(reductionMask));
                    const auto enabled=op("icmp eq","i32",reduction,std::to_string(wrap|0x100u));
                    active=op("or","i1",active,enabled);
                    if(hasOffset){
                        reduce=enabled;
                        reduceMax=op("icmp ne","i32",op("and","i32",state.filter,"128"),"0");
                    }
                }
                if(borderOffset){
                    auto usesBorder=[&](unsigned shift){
                        return emit("icmp eq i32 "+emit("and i32 "+state.filter+", "+std::to_string(7u<<shift))+", "+std::to_string(4u<<shift));
                    };
                    auto address=usesBorder(9);
                    if(!oneD)address=emit("or i1 "+address+", "+usesBorder(12));
                    const auto point=emit("icmp eq i32 "+emit("and i32 "+state.filter+", "+std::to_string(mask&~addressMask))+", 128");
                    active=emit("or i1 "+active+", "+emit("and i1 "+address+", "+point));
                }
            }
            if(!hasOffset&&!cubeSample)active=emit("and i1 "+active+", "+emit("fcmp ogt float "+minimum+", "+sparseZero));
            if(comparisonImplicit&&!cubeSample){
                const auto modes=op("and","i32",state.filter,"20");
                const auto mixed=op("or","i1",op("icmp eq","i32",modes,"4"),op("icmp eq","i32",modes,"16"));
                active=op("or","i1",active,op("and","i1",customBorderColor,mixed));
            }
            active=emit("and i1 "+active+", "+emit("and i1 "+state.valid+", "+view.valid));
            active=emit("and i1 "+active+", "+emit("icmp ne i32 "+levels+", 0"));
            active=emit("and i1 "+active+", "+emit("fcmp ole float "+minimum+", "+maxMip));
            const auto start=base+"point",done=base+"point.done";
            replacement+="  br i1 "+active+", label "+start+", label "+done+"\n"+start.substr(1)+":\n";
            const auto dims=emit("call %dx.types.Dimensions @dx.op.getDimensions(i32 72, "+args[1]+", i32 0)");
            auto dim=[&](unsigned i){return emit("extractvalue %dx.types.Dimensions "+dims+", "+std::to_string(i));};
            const std::array<std::string,2> extents{dim(0),oneD?"1":dim(1)};
            state.filter=op("and","i32",state.filter,std::to_string(addressMask|0x15u));
            const auto lod=explicitLod?op("fadd","float",requestedLod,state.bias):comparisonZero?state.bias:std::string{};
            auto footprint=filterFootprint(emit,state,extents,dx,dy,levels,lod,opcode==61?farg(10):"",
                sampleClamp,minimum,false,false,false,true);
            footprint.direction={sparseZero,sparseZero};
            if(oneD){
                footprint.filterCount=footprint.tapStride=select(footprint.linear,"i32","2","1");
                footprint.total=op("mul","i32",footprint.tapStride,footprint.mipCount);
            }
            std::string cubeView,cubeSampler;
            auto tapStart=start;
            if(cubeSample){
                const auto last=select(op("icmp eq","i32",footprint.mipCount,"2"),"i32",footprint.highMip,footprint.firstMip);
                const auto extent=emit("uitofp i32 "+op("lshr","i32",extents[0],last)+" to float");
                auto margin=[&](const std::string &coord){return binary(36,coord,op("fsub","float",sparseOne,coord));};
                const auto distance=op("fmul","float",extent,binary(36,margin(uv[0]),margin(uv[1])));
                const auto edge=op("fcmp olt","float",distance,sparseHalf);
                const auto correct=comparison?op("or","i1",op("fcmp ogt","float",minimum,sparseZero),
                    op("and","i1",edge,op("icmp ne","i32",op("and","i32",state.filter,"20"),"0"))):edge;
                tapStart=base+"cube.taps";
                replacement+="  br i1 "+correct+", label "+tapStart+", label "+done+"\n"+tapStart.substr(1)+":\n";
                cubeView=unclampedHandle(emit,bound->second,*range);
                const auto reg=sampleRange->table*companionCount;
                cubeSampler=companionHandle(emit,samplerCompanionSpace,reg,companionCount,
                    op("add","i32",metadata.slot,std::to_string(reg)),sampleBinding->resource.samplerType,true);
                if(cubeView.empty()||cubeSampler.empty())return false;
            }
            const auto loop=base+"tap",iterator=base+"tap.index",next=base+"tap.next";
            const auto mipFraction=unary(22,footprint.fixedLod);
            replacement+="  br label "+loop+"\n"+loop.substr(1)+":\n";
            replacement+="  "+iterator+" = phi i32 [ 0, "+tapStart+" ], [ "+next+", "+loop+" ]\n";
            std::map<unsigned,std::string> accum,projected;
            for(const auto &item:values){
                const auto lane=item.first;
                const auto stem=base+"tap."+std::to_string(lane);
                accum[lane]=stem+".accum";projected[lane]=stem+".value";
                const auto initial=lane==4?std::string("i1 [ true"):"float [ "+sparseZero;
                replacement+="  "+accum[lane]+" = phi "+initial+", "+tapStart+" ], [ "+projected[lane]+", "+loop+" ]\n";
            }
            const auto tap=filterTap(emit,state,footprint,extents,uv,offsets,iterator,false,projectedCube.face,true);
            const auto upper=op("icmp uge","i32",iterator,footprint.tapStride);
            const auto blend=op("icmp eq","i32",footprint.mipCount,"2");
            auto weight=select(blend,"float",select(upper,"float",mipFraction,
                op("fsub","float",sparseOne,mipFraction)),sparseOne);
            weight=op("fmul","float",weight,select(footprint.linear,"float",tap.weight,sparseOne));
            const auto contributes=op("fcmp ogt","float",weight,sparseZero);
            const auto first=reduce.empty()?std::string{}:op("icmp eq","i32",iterator,"0");
            const auto loaded=base+"texel";
            RawCall fetch=call;
            if(cubeSample){
                std::array<std::string,2> center;
                const auto extent=emit("uitofp i32 "+tap.extent[0]+" to float");
                const auto inner=op("fsub","float",sparseOne,op("fdiv","float",sparseOne,extent));
                auto major=sparseOne;
                for(unsigned q=0;q<2;++q){
                    const auto texel=op("fadd","float",emit("sitofp i32 "+tap.coordinate[q]+" to float"),sparseHalf);
                    const auto position=op("fsub","float",op("fdiv","float",op("fmul","float",texel,"2.000000e+00"),extent),sparseOne);
                    center[q]=binary(36,sparseOne,binary(35,"-1.000000e+00",position));
                    major=select(op("icmp uge","i32",tap.coordinate[q],tap.extent[q]),"float",inner,major);
                }
                const auto direction=cubeVector(emit,tap.face,center[0],center[1],major);
                fetch.name=component=="half"?"@dx.op.sampleLevel.f16":"@dx.op.sampleLevel.f32";
                Fields tapArgs={"i32 62","%dx.types.Handle "+cubeView,"%dx.types.Handle "+cubeSampler,
                    "float "+direction[0],"float "+direction[1],"float "+direction[2],args[6],
                    "i32 undef","i32 undef","i32 undef","float "+emit("uitofp i32 "+tap.mip+" to float")};
                replacement+=rawRender(fetch,tapArgs,loaded,false);
                declarations.insert("declare "+call.type+" "+fetch.name+
                    "(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, float, i32, i32, i32, float)");
            }else{
                Fields loadArgs={"i32 66",args[1],"i32 "+tap.mip,"i32 "+tap.coordinate[0],oneD?"i32 undef":"i32 "+tap.coordinate[1],
                    "i32 undef","i32 0",oneD?"i32 undef":"i32 0","i32 undef"};
                if(array){
                    const auto axis=oneD?1u:2u;
                    const auto maximum=emit("uitofp i32 "+emit("sub i32 "+dim(axis)+", 1")+" to float");
                    const auto slice=binary(36,maximum,binary(35,sparseZero,unary(26,farg(3+axis))));
                    loadArgs[3+axis]="i32 "+emit("fptoui float "+slice+" to i32");
                }
                fetch.name=loadName;
                replacement+=rawRender(fetch,loadArgs,loaded,false);
                declarations.insert("declare "+call.type+" "+loadName+
                    "(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i32)");
            }
            declarations.insert("declare %dx.types.Dimensions @dx.op.getDimensions(i32, %dx.types.Handle, i32)");
            for(const auto &item:values){
                const auto lane=item.first;
                auto value=sampleComponent(loaded,lane);
                if(lane==4){
                    const auto resident=select(contributes,"i1",value,"true");
                    replacement+="  "+projected[lane]+" = and i1 "+accum[lane]+", "+resident+"\n";
                    continue;
                }
                if(component=="half")value=emit("fpext half "+value+" to float");
                if(comparison){
                    if(comparisonImplicit&&!cubeSample)value=select(tap.valid,"float",value,border);
                    value=compareDepth(function,reference,value);
                }
                const auto weighted=select(contributes,"float",op("fmul","float",value,weight),sparseZero);
                if(reduce.empty())replacement+="  "+projected[lane]+" = fadd float "+accum[lane]+", "+weighted+"\n";
                else{
                    const auto &prior=accum[lane];
                    const auto extreme=select(reduceMax,"float",binary(35,prior,value),binary(36,prior,value));
                    const auto reduced=select(first,"float",value,select(contributes,"float",extreme,prior));
                    const auto sum=op("fadd","float",prior,weighted);
                    replacement+="  "+projected[lane]+" = select i1 "+reduce+", float "+reduced+", float "+sum+"\n";
                }
            }
            replacement+="  "+next+" = add i32 "+iterator+", 1\n";
            const auto more=op("icmp ult","i32",next,footprint.total);
            const auto finish=base+"tap.finish";
            replacement+="  br i1 "+more+", label "+loop+", label "+finish+"\n"+finish.substr(1)+":\n";
            if(component=="half")for(auto &item:projected)if(item.first!=4)
                item.second=emit("fptrunc float "+item.second+" to half");
            replacement+="  br label "+done+"\n"+done.substr(1)+":\n";
            auto &block=finalBlocks.at(blocks.at(lineIndex));
            for(auto &item:values){
                const auto type=item.first==4?std::string("i1"):component;
                const auto interior=cubeSample?"[ "+item.second+", "+start+" ], ":std::string{};
                item.second=emit("phi "+type+" [ "+item.second+", "+block+" ], "+interior+"[ "+projected.at(item.first)+", "+finish+" ]");
            }
            block=done;
            return true;
        };
        if(comparisonZero||comparisonImplicit){
            const bool halfResult=call.type=="%dx.types.ResRet.f16";
            const auto samplerData=read(emit,metadata,metadata.address,7);
            const auto flags=extract(emit,samplerData,0);
            const auto custom=op("icmp ne","i32",op("and","i32",flags,std::to_string(SamplerMetadataComparisonBorder)),"0");
            replacement+=rawRender(call,args,call.result,true);
            auto native=emit("extractvalue "+call.type+" "+call.result+", 0");
            if(halfResult)native=emit("fpext half "+native+" to float");
            const auto compareFunction=op("and","i32",op("lshr","i32",flags,std::to_string(SamplerMetadataComparisonShift)),"15");
            auto borderColor=emit("bitcast i32 "+extract(emit,samplerData,2)+" to float");
            MetadataAccess view;
            if(!access(emit,bound->second,*range,view))return false;
            const auto viewData=read(emit,view,view.address,15);
            const auto present=op("icmp ne","i32",extract(emit,viewData,1),"0");
            const auto normalized=op("icmp ne","i32",op("and","i32",extract(emit,viewData,2),std::to_string(DescriptorViewUNorm)),"0");
            auto clampUnit=[&](const std::string &value){return binary(36,sparseOne,binary(35,sparseZero,value));};
            const auto referenceValue=args[10].substr(6);
            const auto reference=select(normalized,"float",clampUnit(referenceValue),referenceValue);
            borderColor=select(normalized,"float",clampUnit(borderColor),borderColor);
            auto result=native;
            const auto &sourceBlock=blocks.at(lineIndex);
            if(cubeSample){
                finalBlocks.try_emplace(sourceBlock,sourceBlock.second);
            }else{
                const auto normal=base+"comparison.normal",adjust=base+"comparison.adjust",join=base+"comparison.join";
                const auto active=op("and","i1",custom,metadata.valid);
                replacement+="  br i1 "+active+", label "+adjust+", label "+normal+"\n"+adjust.substr(1)+":\n";
                const auto nativeWhite=op("icmp ne","i32",op("and","i32",flags,std::to_string(SamplerMetadataWhiteBorder)),"0");
                SamplingState state;
                if(!samplingState(emit,*sampleBinding,sampleRange,state))return false;
                const auto nativeColor=select(nativeWhite,"float",sparseOne,sparseZero);
                auto compare=[&](const std::string &color){return compareDepth(compareFunction,reference,color);};
                const auto dims=emit("call %dx.types.Dimensions @dx.op.getDimensions(i32 72, "+args[1]+", i32 0)");
                const unsigned axes=(resource.kind==1||resource.kind==6)?1u:2u;
                auto dim=[&](unsigned lane){return emit("extractvalue %dx.types.Dimensions "+dims+", "+std::to_string(lane));};
                const std::array<std::string,2> extents{dim(0),axes==1?"1":dim(1)};
                const auto loop=base+"comparison.tap",done=base+"comparison.done",iterator=base+"comparison.index";
                const auto sum=base+"comparison.sum",updated=base+"comparison.updated",next=base+"comparison.next";
                std::string linear,mip,distance,mipWeight,count,taps;
                FilterFootprint footprint;
                if(comparisonImplicit){
                    if(axes==1)state.filter=op("and","i32",state.filter,"-65");
                    const auto levels=dim(3);
                    const auto minimum=emit("bitcast i32 "+extract(emit,viewData,0)+" to float");
                    footprint=filterFootprint(emit,state,extents,dx,dy,select(op("icmp ne","i32",levels,"0"),"i32",levels,"1"),
                        "","",comparisonClamp(emit,args,opcode),minimum,false,false,false,true);
                    linear=footprint.linear;
                    taps=emit("uitofp i32 "+footprint.tapCount+" to float");
                    count=op("mul","i32",footprint.tapCount,footprint.mipCount);
                    replacement+="  br label "+loop+"\n"+loop.substr(1)+":\n";
                    replacement+="  "+iterator+" = phi i32 [ 0, "+adjust+" ], [ "+next+", "+loop+" ]\n";
                    replacement+="  "+sum+" = phi float [ "+sparseZero+", "+adjust+" ], [ "+updated+", "+loop+" ]\n";
                    const auto first=op("icmp ult","i32",iterator,footprint.tapCount);
                    mip=select(first,"i32",footprint.firstMip,footprint.highMip);
                    const auto blend=select(op("icmp eq","i32",footprint.mipCount,"2"),"float",unary(22,footprint.fixedLod),sparseZero);
                    mipWeight=select(first,"float",op("fsub","float",sparseOne,blend),blend);
                    const auto tap=emit("uitofp i32 "+op("urem","i32",iterator,footprint.tapCount)+" to float");
                    distance=op("fsub","float",op("fdiv","float",op("fadd","float",tap,sparseHalf),taps),sparseHalf);
                }else linear=op("icmp ne","i32",op("and","i32",state.filter,"68"),"0");
                std::string interior=sparseOne;
                for(unsigned axis=0;axis<axes;++axis){
                    auto extent=extents[axis],coords=args[3+axis].substr(6);
                    if(comparisonImplicit){
                        const auto reduced=op("lshr","i32",extent,mip);
                        extent=select(op("icmp eq","i32",reduced,"0"),"i32","1",reduced);
                        coords=op("fadd","float",uv[axis],op("fmul","float",distance,footprint.direction[axis]));
                    }
                    const auto weight=axisInterior(state,axis,extent,coords,linear);
                    interior=op("fmul","float",interior,weight);
                }
                if(comparisonImplicit){
                    const auto weighted=op("fmul","float",interior,mipWeight);
                    replacement+="  "+updated+" = fadd float "+sum+", "+weighted+"\n";
                    replacement+="  "+next+" = add i32 "+iterator+", 1\n";
                    const auto more=op("icmp ult","i32",next,count);
                    replacement+="  br i1 "+more+", label "+loop+", label "+done+"\n"+done.substr(1)+":\n";
                    interior=op("fdiv","float",updated,taps);
                }
                const auto borderWeight=op("fsub","float",sparseOne,interior);
                const auto correction=op("fmul","float",borderWeight,op("fsub","float",compare(borderColor),compare(nativeColor)));
                const auto enabled=op("and","i1",view.valid,present);
                const auto fixed=clampUnit(op("fadd","float",native,correction));
                const auto adjusted=select(enabled,"float",fixed,native);
                replacement+="  br label "+join+"\n"+normal.substr(1)+":\n  br label "+join+"\n"+join.substr(1)+":\n";
                result=emit("phi float [ "+native+", "+normal+" ], [ "+adjusted+", "+(comparisonImplicit?done:adjust)+" ]");
                finalBlocks[sourceBlock]=join;
            }
            const std::string type=halfResult?"half":"float";
            if(halfResult)result=emit("fptrunc float "+result+" to half");
            std::map<unsigned,std::string> values{{0,result}};
            if(!filteredMipSample(values,compareFunction,reference,borderColor,flags,custom))return false;
            result=values.at(0);
            for(const auto &use:sampleUses.at(lineIndex))if(use.lane<4)
                doc.lines[use.line]="  "+use.result+" = select i1 true, "+type+" "+result+", "+type+" "+result;
            declarations.insert("declare %dx.types.Dimensions @dx.op.getDimensions(i32, %dx.types.Handle, i32)");
            declarations.insert("declare float @dx.op.unary.f32(i32, float)");
            declarations.insert("declare float @dx.op.binary.f32(i32, float, float)");
            line=std::move(replacement);
            continue;
        }
        if(load){
            const auto minimum=emit("bitcast i32 "+bits+" to float");
            const auto count=extract(emit,data,1);
            args[2]="i32 "+projectLoadMip(emit,minimum,count,args[2].substr(4));
            line=std::move(replacement)+rawRender(call,args,call.result,true);
            continue;
        }
        std::string viewPresent,empty;
        if(!sampleRange||clampSample){
            if(sampleRange){
                MetadataAccess view;
                if(!access(emit,bound->second,*range,view))return false;
                data=read(emit,view,view.address,3);
            }
            const auto count=extract(emit,data,1);
            viewPresent=emit("icmp ne i32 "+count+", 0");
            if(clampSample){
                const auto minimum=emit("bitcast i32 "+(sampleRange?extract(emit,data,0):bits)+" to float");
                const auto maximum=emit("uitofp i32 "+emit("sub i32 "+count+", 1")+" to float");
                empty=emit("and i1 "+viewPresent+", "+emit("fcmp ogt float "+minimum+", "+maximum));
                const auto greater=emit("fcmp ogt float "+minimum+", "+requestedLod);
                const auto active=sampleRange?emit("and i1 "+viewPresent+", "+emit("fcmp ogt float "+minimum+", 0.000000e+00")):viewPresent;
                const auto clamp=emit("and i1 "+active+", "+greater);
                args[10]="float "+emit("select i1 "+clamp+", float "+minimum+", "+args[10]);
            }
        }
        auto loadMissing=[&](){
            const auto dimensions=resource.kind==1?1u:resource.kind==2||resource.kind==6?2u:3u;
            const auto offsets=resource.kind==1||resource.kind==6?1u:resource.kind==2||resource.kind==7?2u:3u;
            RawCall missing=call;missing.name=loadName;
            Fields loadArgs={"i32 66",args[1],"i32 -1"};
            for(unsigned i=0;i<3;++i)loadArgs.push_back(i<dimensions?"i32 0":"i32 undef");
            for(unsigned i=0;i<3;++i)loadArgs.push_back(i<offsets?"i32 0":"i32 undef");
            const auto result=base+"missing";
            replacement+=rawRender(missing,loadArgs,result,false);
            declarations.insert("declare "+call.type+" "+loadName+
                "(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i32)");
            return result;
        };
        auto emitPointReduction=[&](const std::string &normalBlock,const std::string &flagValue,
            const FeedbackStaticSampler *staticState,std::map<unsigned,std::string> &merged,std::string &lastBlock)->bool{
            const auto prepare=base+"reduction.prepare",start=base+"reduction.start",
                loop=base+"reduction.loop",done=base+"reduction.done";
            const bool halfResult=call.type=="%dx.types.ResRet.f16";
            const std::string resultType=halfResult?"half":"float";
            const bool explicitMip=!staticState&&(cube||resource.kind==4)&&range->unclampedViewSpace!=UINT32_MAX;
            const auto hasOffset=[](const std::string &arg){return arg!="i32 undef"&&arg!="i32 0";};
            const bool volumeOffset=explicitMip&&!cube&&std::any_of(args.begin()+7,args.begin()+10,hasOffset);
            if(staticState||explicitMip)replacement+="  br label "+prepare+"\n";
            else{
                const auto reductionActive=emit("icmp ne i32 "+emit("and i32 "+flagValue+", 4")+", 0");
                replacement+="  br i1 "+reductionActive+", label "+prepare+", label "+done+"\n";
            }
            replacement+=prepare.substr(1)+":\n";
            auto fi=[&](const std::string &value){return emit("uitofp i32 "+value+" to float");};
            auto testBit=[&](const std::string &value,unsigned mask){
                return op("icmp ne","i32",op("and","i32",value,std::to_string(mask)),"0");
            };
            auto mul=[&](const std::string &a,const std::string &b){return op("fmul","float",a,b);};
            auto add=[&](const std::string &a,const std::string &b){return op("fadd","float",a,b);};
            auto sub=[&](const std::string &a,const std::string &b){return op("fsub","float",a,b);};
            auto div=[&](const std::string &a,const std::string &b){return op("fdiv","float",a,b);};
            const std::string zero="0.000000e+00",one="1.000000e+00",half="5.000000e-01";
            std::string stateFlags,filter,bias,minimum,maximum;
            MetadataAccess resourceMetadata;
            if(staticState){
                auto constant=[&](float value){
                    std::uint32_t raw=0;std::memcpy(&raw,&value,sizeof(raw));
                    return emit("bitcast i32 "+std::to_string(raw)+" to float");
                };
                stateFlags=std::to_string(staticState->aliasFlags);
                filter=std::to_string(staticState->filterAddress);
                bias=constant(staticState->bias);minimum=constant(staticState->minLOD);maximum=constant(staticState->maxLOD);
                resourceMetadata=metadata;
            }else{
                stateFlags=extract(emit,read(emit,metadata,metadata.address,1),0);
                const auto stateAddress=select(metadata.valid,"i32",op("add","i32",metadata.address,"24"),"-1");
                const auto state=read(emit,metadata,stateAddress,15);
                filter=extract(emit,state,0);
                bias=emit("bitcast i32 "+extract(emit,state,1)+" to float");
                minimum=emit("bitcast i32 "+extract(emit,state,2)+" to float");
                maximum=emit("bitcast i32 "+extract(emit,state,3)+" to float");
                if(!access(emit,bound->second,*range,resourceMetadata))return false;
            }
            const auto vm=read(emit,resourceMetadata,resourceMetadata.address,15);
            const auto viewMin=emit("bitcast i32 "+extract(emit,vm,0)+" to float");
            const auto mipCount=extract(emit,vm,1),components=extract(emit,vm,2);
            const auto viewMax=fi(op("sub","i32",mipCount,"1"));
            std::string clampedSample,blendMips;
            auto reductionEnabled=resourceMetadata.valid;
            if(!staticState){
                reductionEnabled=op("and","i1",metadata.valid,reductionEnabled);
                auto enabled=testBit(stateFlags,SamplerMetadataPointMipReduction);
                if(explicitMip){
                    clampedSample=testBit(stateFlags,SamplerMetadataUnclampedMip);
                    if(!volumeOffset)clampedSample=op("and","i1",clampedSample,op("fcmp ogt","float",viewMin,zero));
                    blendMips=op("and","i1",clampedSample,testBit(filter,1));
                    enabled=op("or","i1",enabled,clampedSample);
                }
                reductionEnabled=op("and","i1",reductionEnabled,enabled);
            }
            reductionEnabled=op("and","i1",reductionEnabled,op("icmp ne","i32",mipCount,"0"));
            auto fallbackValues=merged;
            if(mipResource&&!clampSample){
                const auto emptyView=op("and","i1",reductionEnabled,op("fcmp ogt","float",viewMin,viewMax));
                const auto missingResult=loadMissing();
                for(auto &item:fallbackValues){
                    const auto type=item.first==4?std::string("i1"):resultType;
                    item.second=select(emptyView,type,sampleComponent(missingResult,item.first),item.second);
                }
            }
            reductionEnabled=op("and","i1",reductionEnabled,op("fcmp ole","float",viewMin,viewMax));
            const bool planar=resource.kind==2||resource.kind==7;
            const unsigned dimensions=(resource.kind==1||resource.kind==6)?1u:(planar?2u:3u);
            std::array<std::string,3> gradientX{zero,zero,zero},gradientY{zero,zero,zero};
            std::array<std::string,2> direction{zero,zero};
            if(!explicitLod&&!cube)for(unsigned q=0;q<dimensions;++q){
                gradientX[q]=opcode==63?farg(10+q):unary(83,farg(3+q));
                gradientY[q]=opcode==63?farg(13+q):unary(84,farg(3+q));
            }
            replacement+="  br i1 "+reductionEnabled+", label "+start+", label "+done+"\n"+start.substr(1)+":\n";
            std::string ideal=explicitLod?requestedLod:zero,tapCount="1";
            if(!explicitLod){
                const auto dims=emit("call %dx.types.Dimensions @dx.op.getDimensions(i32 72, "+args[1]+", i32 0)");
                std::array<std::string,3> extent{one,one,one};
                for(unsigned q=0;q<(cube?2u:dimensions);++q)
                    extent[q]=fi(emit("extractvalue %dx.types.Dimensions "+dims+", "+std::to_string(q)));
                if(planar||cube){
                    const auto x=cube?dx:std::array<std::string,2>{gradientX[0],gradientX[1]};
                    const auto y=cube?dy:std::array<std::string,2>{gradientY[0],gradientY[1]};
                    const auto maxAniso=fi(emit("call i32 @dx.op.binary.i32(i32 37, i32 1, i32 "+
                        op("and","i32",op("lshr","i32",filter,"15"),"31")+")"));
                    const auto footprint=samplingFootprint2D(emit,x,y,{extent[0],extent[1]},cube?one:maxAniso);
                    ideal=unary(23,cube?footprint.majorLength:footprint.minorLength);
                    if(planar){
                        direction=footprint.direction;
                        tapCount=emit("fptoui float "+unary(28,footprint.tapRatio)+" to i32");
                    }
                }else{
                    std::string xx=zero,yy=zero,xy=zero;
                    for(unsigned q=0;q<dimensions;++q){
                        const auto x=mul(gradientX[q],extent[q]),y=mul(gradientY[q],extent[q]);
                        xx=add(xx,mul(x,x));yy=add(yy,mul(y,y));xy=add(xy,mul(x,y));
                    }
                    auto majorMetric=binary(35,xx,yy);
                    if(dimensions==3){
                        const auto delta=sub(xx,yy);
                        const auto eigen=mul(half,add(add(xx,yy),unary(24,add(mul(delta,delta),mul("4.000000e+00",mul(xy,xy))))));
                        const auto nondegenerate=op("fcmp ogt","float",sub(mul(xx,yy),mul(xy,xy)),zero);
                        const auto finite=emit("call i1 @dx.op.isSpecialFloat.f32(i32 10, float "+eigen+")");
                        const auto useEigen=op("and","i1",nondegenerate,finite);
                        majorMetric=select(explicitMip?op("and","i1",useEigen,emit("xor i1 "+clampedSample+", true")):useEigen,"float",eigen,majorMetric);
                    }
                    ideal=unary(23,unary(24,majorMetric));
                }
            }
            auto lod=add(ideal,bias);
            if(opcode==61)lod=add(lod,farg(10));
            lod=binary(35,minimum,binary(36,maximum,lod));
            const auto clampIndex=opcode==60?10u:opcode==61?11u:opcode==63?16u:UINT32_MAX;
            if(clampIndex!=UINT32_MAX&&farg(clampIndex)!="undef")lod=binary(35,lod,farg(clampIndex));
            const auto filterLod=binary(35,viewMin,binary(35,zero,lod));
            lod=binary(36,viewMax,filterLod);
            const auto fixed=mul(unary(26,mul(lod,"2.560000e+02")),"3.906250e-03");
            auto selectedMip=binary(36,viewMax,unary(27,add(fixed,half)));
            std::string mipFraction;
            if(explicitMip){
                const auto lower=unary(27,fixed);
                mipFraction=sub(fixed,lower);
                selectedMip=select(blendMips,"float",lower,selectedMip);
                const auto interpolate=op("and","i1",blendMips,op("fcmp ogt","float",mipFraction,zero));
                tapCount=select(interpolate,"i32","2","1");
            }
            std::string firstSampler,otherSampler;
            if(staticState){
                const auto reg=staticState->packedStaticRegister;
                firstSampler=companionHandle(emit,packedStaticSamplerSpace,reg,1,std::to_string(reg),
                    sampleBinding->resource.samplerType,false);
                otherSampler=(staticState->aliasFlags&SamplerMetadataPackedOpaqueBlack)?
                    companionHandle(emit,packedStaticSamplerSpace,reg+1,1,std::to_string(reg+1),
                        sampleBinding->resource.samplerType,false):firstSampler;
            }else{
                const auto reductionSlotValid=op("and","i1",metadata.valid,op("icmp ult","i32",metadata.slot,std::to_string(companionCount)));
                const auto reductionSlot=select(reductionSlotValid,"i32",metadata.slot,"0");
                auto samplerFor=[&](std::uint32_t table){
                    const auto reg=table*companionCount;
                    const auto index=op("add","i32",reductionSlot,std::to_string(reg));
                    return companionHandle(emit,samplerCompanionSpace,reg,companionCount,index,
                        sampleBinding->resource.samplerType,true);
                };
                firstSampler=samplerFor(sampleRange->table+packedBorderCompanionRegisterBase);
                otherSampler=samplerFor(sampleRange->table);
            }
            if(firstSampler.empty()||otherSampler.empty())return false;
            auto tapResource=args[1];
            if(range->unclampedViewSpace!=UINT32_MAX){
                const auto alias=unclampedHandle(emit,bound->second,*range);
                if(alias.empty())return false;
                tapResource="%dx.types.Handle "+alias;
            }
            const auto opaque=testBit(stateFlags,SamplerMetadataPackedOpaqueBlack);
            const auto maximumReduction=testBit(filter,128);
            std::array<std::string,4> requestedColor{zero,zero,zero,one};
            std::string arbitrary="false";
            if(!staticState&&std::any_of(merged.begin(),merged.end(),[](const auto &entry){return entry.first<4;})){
                const auto colorAddress=select(metadata.valid,"i32",op("add","i32",metadata.address,"8"),"-1");
                const auto colorData=read(emit,metadata,colorAddress,15);
                for(unsigned q=0;q<4;++q)requestedColor[q]=emit("bitcast i32 "+extract(emit,colorData,q)+" to float");
                arbitrary=op("and","i1",testBit(stateFlags,SamplerMetadataCustomBorder),emit("xor i1 "+opaque+", true"));
            }
            const auto iterator=base+"reduction.index",next=base+"reduction.next";
            std::map<unsigned,std::string> accum,values;
            replacement+="  br label "+loop+"\n"+loop.substr(1)+":\n  "+iterator+" = phi i32 [ 0, "+start+" ], [ "+next+", "+loop+" ]\n";
            for(const auto &item:merged){
                const auto lane=item.first;
                const auto type=lane==4?std::string("i1"):resultType;
                const auto initial=lane==4?std::string("true"):zero;
                const auto stem=base+"reduction."+std::to_string(lane);
                accum[lane]=stem+".accum";values[lane]=stem+".value";
                replacement+="  "+accum[lane]+" = phi "+type+" [ "+initial+", "+start+" ], [ "+values[lane]+", "+loop+" ]\n";
            }
            const auto distance=sub(div(add(fi(iterator),half),fi(tapCount)),half);
            RawCall tap=call;
            tap.name="@dx.op.sampleLevel."+call.name.substr(call.name.rfind('.')+1);
            Fields tapArgs(args.begin(),args.begin()+10);
            tapArgs[1]=tapResource;
            tapArgs[0]="i32 62";tapArgs[2]="%dx.types.Handle "+firstSampler;
            if(planar&&!explicitLod)for(unsigned q=0;q<2;++q)
                tapArgs[3+q]="float "+add(farg(3+q),mul(distance,direction[q]));
            const auto tapMip=explicitMip?add(selectedMip,fi(iterator)):selectedMip;
            if(volumeOffset){
                const auto level=emit("fptoui float "+tapMip+" to i32");
                const auto size=emit("call %dx.types.Dimensions @dx.op.getDimensions(i32 72, "+tapResource+", i32 "+level+")");
                const auto filterBit=select(op("fcmp ogt","float",filterLod,zero),"i32","16","4");
                const auto point=op("icmp eq","i32",op("and","i32",filter,filterBit),"0");
                for(unsigned axis=0;axis<3;++axis)if(hasOffset(args[7+axis])){
                    const auto extent=fi(emit("extractvalue %dx.types.Dimensions "+size+", "+std::to_string(axis)));
                    const auto offset=emit("sitofp "+args[7+axis]+" to float");
                    const auto texel=mul(farg(3+axis),extent);
                    const auto center=select(point,"float",add(unary(27,texel),half),texel);
                    tapArgs[3+axis]="float "+div(add(center,offset),extent);
                    tapArgs[7+axis]="i32 0";
                }
                declarations.insert("declare %dx.types.Dimensions @dx.op.getDimensions(i32, %dx.types.Handle, i32)");
            }
            auto sampleLod=tapMip;
            if(explicitMip&&!cube){
                const auto mixed=op("xor","i1",testBit(filter,16),testBit(filter,4));
                sampleLod=select(op("and","i1",clampedSample,mixed),"float",filterLod,tapMip);
            }
            tapArgs.push_back("float "+sampleLod);
            const auto first=base+"reduction.first",other=base+"reduction.other";
            replacement+=rawRender(tap,tapArgs,first,false);
            if(otherSampler!=firstSampler){
                tapArgs[2]="%dx.types.Handle "+otherSampler;
                replacement+=rawRender(tap,tapArgs,other,false);
            }
            const auto firstIteration=op("icmp eq","i32",iterator,"0");
            for(const auto &item:merged){
                const auto lane=item.first;
                const auto type=lane==4?std::string("i1"):resultType;
                auto value=sampleComponent(first,lane);
                std::string reduced;
                if(lane==4){
                    if(explicitMip)value=select(clampedSample,type,sampleComponent(other,lane),value);
                    reduced=op("and","i1",accum[lane],value);
                }else{
                    if(otherSampler!=firstSampler){
                        const auto otherValue=emit("extractvalue "+call.type+" "+other+", "+std::to_string(lane));
                        const auto channel=op("and","i32",op("lshr","i32",components,std::to_string(lane*3)),"7");
                        const auto whiteChannel=op("and","i1",opaque,op("icmp eq","i32",channel,"3"));
                        const auto opaqueValue=select(whiteChannel,type,otherValue,value);
                        if(!staticState){
                            const auto low=halfResult?emit("fpext half "+value+" to float"):value;
                            const auto high=halfResult?emit("fpext half "+otherValue+" to float"):otherValue;
                            const auto color=mappedBorderColor(requestedColor,channel,"float");
                            const auto clamped=binary(35,low,binary(36,high,color));
                            auto borderValue=select(op("fcmp uno","float",low,high),"float",low,clamped);
                            if(halfResult)borderValue=emit("fptrunc float "+borderValue+" to half");
                            value=select(arbitrary,type,borderValue,opaqueValue);
                            if(explicitMip)value=select(clampedSample,type,otherValue,value);
                        }else value=opaqueValue;
                    }
                    const auto a=halfResult?emit("fpext half "+accum[lane]+" to float"):accum[lane];
                    const auto b=halfResult?emit("fpext half "+value+" to float"):value;
                    reduced=select(maximumReduction,"float",binary(35,a,b),binary(36,a,b));
                    if(explicitMip)reduced=select(blendMips,"float",add(mul(a,sub(one,mipFraction)),mul(b,mipFraction)),reduced);
                    if(halfResult)reduced=emit("fptrunc float "+reduced+" to half");
                }
                replacement+="  "+values[lane]+" = select i1 "+firstIteration+", "+type+" "+value+", "+type+" "+reduced+"\n";
            }
            replacement+="  "+next+" = add i32 "+iterator+", 1\n";
            const auto more=op("icmp ult","i32",next,tapCount);
            replacement+="  br i1 "+more+", label "+loop+", label "+done+"\n"+done.substr(1)+":\n";
            for(auto &item:merged){
                const auto type=item.first==4?std::string("i1"):resultType;
                const auto normalIncoming=staticState||explicitMip?std::string{}:"[ "+item.second+", "+normalBlock+" ], ";
                item.second=emit("phi "+type+" "+normalIncoming+"[ "+fallbackValues.at(item.first)+", "+prepare+" ], [ "+
                    values.at(item.first)+", "+loop+" ]");
            }
            if(!explicitLod){
                declarations.insert("declare %dx.types.Dimensions @dx.op.getDimensions(i32, %dx.types.Handle, i32)");
                if(planar||cube)declarations.insert("declare i32 @dx.op.binary.i32(i32, i32, i32)");
                if(planar||cube||dimensions==3)declarations.insert("declare i1 @dx.op.isSpecialFloat.f32(i32, float)");
            }
            declarations.insert("declare float @dx.op.unary.f32(i32, float)");
            declarations.insert("declare float @dx.op.binary.f32(i32, float, float)");
            if(merged.count(4))declarations.insert("declare i1 @dx.op.checkAccessFullyMapped.i32(i32, i32)");
            declarations.insert("declare "+call.type+" "+tap.name+"(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, float, i32, i32, i32, float)");
            lastBlock=done;
            return true;
        };
        std::map<unsigned,std::string> merged,missingValues;
        const auto viewBlock=base+"view",emptyBlock=base+"empty",viewJoin=base+"view.join";
        if(clampSample){
            replacement+="  br i1 "+empty+", label "+emptyBlock+", label "+viewBlock+"\n"+emptyBlock.substr(1)+":\n";
            const auto missing=loadMissing();
            for(const auto &use:sampleUses.at(lineIndex))if(!missingValues.count(use.lane))
                missingValues.emplace(use.lane,sampleComponent(missing,use.lane));
            replacement+="  br label "+viewJoin+"\n"+viewBlock.substr(1)+":\n";
        }
        if(sampleRange){
            if(explicitLod){
                const auto mask=emit("and i32 "+bits+", "+std::to_string(SamplerMetadataPointMip));
                const auto point=emit("icmp ne i32 "+mask+", 0");
                const auto lod=args[10].substr(6);
                const auto positive=emit("fcmp oge float "+lod+", 0.000000e+00");
                const auto bounded=emit("fcmp olt float "+lod+", 1.500000e+01");
                const auto finite=emit("and i1 "+positive+", "+bounded);
                const auto safe=emit("select i1 "+finite+", float "+lod+", float 0.000000e+00");
                const auto integer=emit("fptoui float "+safe+" to i32");
                const auto floor=emit("uitofp i32 "+integer+" to float");
                const auto fraction=emit("fsub float "+safe+", "+floor);
                const auto halfway=emit("fcmp oeq float "+fraction+", 5.000000e-01");
                const auto round=emit("and i1 "+point+", "+halfway);
                const auto upper=emit("fadd float "+floor+", 1.000000e+00");
                const auto corrected=emit("select i1 "+round+", float "+upper+", "+args[10]);
                args[10]="float "+corrected;
            }
            const bool packedProjection=customBorder&&sampleRange->packedBorder;
            if(!packedProjection)replacement+=rawRender(call,args,call.result,true);
            if(customBorder){
                const auto flagValue=sampleRange->local?std::string("1"):borderFlag(emit);
                if(flagValue.empty())return false;
                std::string active;
                if(sampleRange->local){
                    if(bits.empty())bits=extract(emit,read(emit,metadata,metadata.address,1),0);
                    const auto mask=SamplerMetadataCustomBorder|SamplerMetadataPackedOpaqueBlack;
                    active=emit("icmp ne i32 "+emit("and i32 "+bits+", "+std::to_string(mask))+", 0");
                }else active=emit("icmp ne i32 "+emit("and i32 "+flagValue+", 1")+", 0");
                const auto normal=base+"normal",borderBlock=base+"border",join=base+"join";
                std::map<unsigned,std::string> primary,normalValues,adjusted;
                if(packedProjection){
                    replacement+="  br i1 "+active+", label "+borderBlock+", label "+normal+"\n"+normal.substr(1)+":\n";
                    if(opcode==60&&args.size()==11&&begins(args[10],"float %")&&model[0]=="!\"ps\""&&
                        (resource.kind==2||resource.kind==7)&&call.type=="%dx.types.ResRet.f32"&&
                        sampleRange->stride==sizeof(DescriptorFeedbackSamplerMetadata)){
                        const auto offset=emit("add i32 "+metadata.address+", 24");
                        const auto address=emit("select i1 "+metadata.valid+", i32 "+offset+", i32 -1");
                        const auto filter=extract(emit,read(emit,metadata,address,1),0);
                        const auto linear=emit("icmp eq i32 "+emit("and i32 "+filter+", 85")+", 21");
                        const auto positive=emit("fcmp ogt "+args[10]+", 0.000000e+00");
                        const auto clamped=emit("and i1 "+linear+", "+positive);
                        const auto lod=emit("call float @dx.op.calculateLOD.f32(i32 81, "+args[1]+", "+args[2]+", "+
                            args[3]+", "+args[4]+", float undef, i1 true)");
                        const auto level=emit("call float @dx.op.binary.f32(i32 35, float "+lod+", "+args[10]+")");
                        const auto minimum=emit("select i1 "+clamped+", float "+level+", "+args[10]);
                        RawCall grad=call;
                        grad.name="@dx.op.sampleGrad.f32";
                        Fields gradArgs(args.begin(),args.begin()+10);
                        gradArgs[0]="i32 63";
                        for(unsigned axis=83;axis<=84;++axis){
                            for(unsigned q=3;q<=4;++q){
                                const auto derivative=emit("call float @dx.op.unary.f32(i32 "+std::to_string(axis)+", "+args[q]+")");
                                gradArgs.push_back("float "+emit("select i1 "+clamped+", float 0.000000e+00, float "+derivative));
                            }
                            gradArgs.push_back("float undef");
                        }
                        gradArgs.push_back("float "+minimum);
                        replacement+=rawRender(grad,gradArgs,call.result,true);
                        declarations.insert("declare float @dx.op.calculateLOD.f32(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, i1)");
                        declarations.insert("declare float @dx.op.binary.f32(i32, float, float)");
                        declarations.insert("declare float @dx.op.unary.f32(i32, float)");
                        declarations.insert("declare %dx.types.ResRet.f32 @dx.op.sampleGrad.f32(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, float, i32, i32, i32, float, float, float, float, float, float, float)");
                    }else replacement+=rawRender(call,args,call.result,true);
                    for(const auto &use:sampleUses.at(lineIndex))if(!normalValues.count(use.lane))
                        normalValues.emplace(use.lane,sampleComponent(call.result,use.lane));
                    replacement+="  br label "+join+"\n"+borderBlock.substr(1)+":\n";
                }else{
                    for(const auto &use:sampleUses.at(lineIndex))if(use.lane<4&&!primary.count(use.lane))
                        primary.emplace(use.lane,emit("extractvalue "+call.type+" "+call.result+", "+std::to_string(use.lane)));
                    normalValues=primary;
                    replacement+="  br i1 "+active+", label "+borderBlock+", label "+normal+"\n"+borderBlock.substr(1)+":\n";
                }
                if(bits.empty())bits=extract(emit,read(emit,metadata,metadata.address,1),0);
                const bool halfResult=call.type=="%dx.types.ResRet.f16";
                const bool integer=call.type!="%dx.types.ResRet.f32"&&!halfResult;
                const std::string colorType=integer?"i32":"float";
                const std::string resultType=call.type=="%dx.types.ResRet.i16"?"i16":halfResult?"half":colorType;
                auto custom=emit("icmp ne i32 "+emit("and i32 "+bits+", "+std::to_string(SamplerMetadataCustomBorder))+", 0");
                const auto packedOpaque=emit("icmp ne i32 "+emit("and i32 "+bits+", "+std::to_string(SamplerMetadataPackedOpaqueBlack))+", 0");
                if(!packedProjection)custom=emit("and i1 "+custom+", "+emit("xor i1 "+packedOpaque+", true"));
                const auto uintBorder=emit("icmp ne i32 "+emit("and i32 "+bits+", "+std::to_string(SamplerMetadataUintBorder))+", 0");
                const auto white=emit("icmp ne i32 "+emit("and i32 "+bits+", "+std::to_string(SamplerMetadataWhiteBorder))+", 0");
                const auto colorOffset=emit("add i32 "+metadata.address+", 8");
                const auto colorAddress=emit("select i1 "+metadata.valid+", i32 "+colorOffset+", i32 -1");
                const auto colorData=read(emit,metadata,colorAddress,15);
                std::array<std::string,4> color;
                for(unsigned i=0;i<4;++i){
                    const auto raw=extract(emit,colorData,i);
                    color[i]=integer?raw:emit("bitcast i32 "+raw+" to float");
                }
                MetadataAccess view;
                if(!access(emit,bound->second,*range,view))return false;
                const auto viewData=read(emit,view,view.address,15);
                const auto present=emit("icmp ne i32 "+extract(emit,viewData,1)+", 0");
                const auto swizzle=extract(emit,viewData,2);
                const auto correctType=integer?uintBorder:emit("xor i1 "+uintBorder+", true");
                const auto enabled=emit("and i1 "+emit("and i1 "+custom+", "+present)+", "+correctType);
                std::string unsigned8,unsigned16,signed8,signed16,packed,stencil,reductionBorder;
                if(integer){
                    const auto format=extract(emit,viewData,3);
                    auto formats=[&](std::initializer_list<unsigned> values){
                        std::string result="false";
                        for(auto value:values)result=emit("or i1 "+result+", "+emit("icmp eq i32 "+format+", "+std::to_string(value)));
                        return result;
                    };
                    stencil=formats({22,47});
                    unsigned8=formats({30,50,62,22,47});unsigned16=formats({12,36,57});
                    signed8=formats({32,52,64});signed16=formats({14,38,59});packed=formats({25});
                }else{
                    reductionBorder=emit("icmp ne i32 "+emit("and i32 "+bits+", "+std::to_string(SamplerMetadataReductionBorder))+", 0");
                    const auto rangeBits=emit("and i32 "+swizzle+", "+std::to_string(DescriptorViewUNorm|DescriptorViewSNorm));
                    const auto normalized=emit("icmp ne i32 "+rangeBits+", 0");
                    const auto signedRange=emit("icmp eq i32 "+rangeBits+", "+std::to_string(DescriptorViewSNorm));
                    const auto lower=emit("select i1 "+signedRange+", float -1.000000e+00, float 0.000000e+00");
                    for(auto &value:color){
                        const auto low=emit("call float @dx.op.binary.f32(i32 35, float "+lower+", float "+value+")");
                        const auto clamped=emit("call float @dx.op.binary.f32(i32 36, float 1.000000e+00, float "+low+")");
                        value=emit("select i1 "+normalized+", float "+clamped+", float "+value);
                    }
                    declarations.insert("declare float @dx.op.binary.f32(i32, float, float)");
                }
                const auto validSlot=emit("and i1 "+metadata.valid+", "+emit("icmp ult i32 "+metadata.slot+", "+std::to_string(companionCount)));
                const auto safeSlot=emit("select i1 "+validSlot+", i32 "+metadata.slot+", i32 0");
                auto dynamicCompanion=[&](std::uint32_t table){
                    const auto reg=table*companionCount;
                    const auto index=emit("add i32 "+safeSlot+", "+std::to_string(reg));
                    return companionHandle(emit,samplerCompanionSpace,reg,companionCount,index,
                        sampleBinding->resource.samplerType,true);
                };
                if(packedProjection){
                    const auto transparentSampler=dynamicCompanion(sampleRange->table+packedBorderCompanionRegisterBase);
                    if(transparentSampler.empty())return false;
                    auto transparentArgs=args;transparentArgs[2]="%dx.types.Handle "+transparentSampler;
                    const auto transparent=base+"transparent";
                    replacement+=rawRender(call,transparentArgs,transparent,false);
                    for(const auto &item:normalValues)
                        primary.emplace(item.first,sampleComponent(transparent,item.first));
                }
                const auto alternateSampler=dynamicCompanion(sampleRange->table);
                if(alternateSampler.empty())return false;
                auto alternateArgs=args;alternateArgs[2]="%dx.types.Handle "+alternateSampler;
                const auto alternate=base+"alternate";
                replacement+=rawRender(call,alternateArgs,alternate,false);
                const auto edge=emit("icmp ne i32 "+emit("and i32 "+bits+", "+std::to_string(SamplerMetadataEdgeReduction))+", 0");
                std::string interior,maximum,adjustBlock=borderBlock;
                if(planarSample){
                    const auto edgeBlock=base+"edge";
                    adjustBlock=base+"adjust";
                    replacement+="  br i1 "+edge+", label "+edgeBlock+", label "+adjustBlock+"\n"+edgeBlock.substr(1)+":\n";
                    SamplingState state;
                    if(!samplingState(emit,*sampleBinding,sampleRange,state))return false;
                    const auto dims=emit("call %dx.types.Dimensions @dx.op.getDimensions(i32 72, "+args[1]+", i32 0)");
                    declarations.insert("declare %dx.types.Dimensions @dx.op.getDimensions(i32, %dx.types.Handle, i32)");
                    auto dim=[&](unsigned axis){return emit("extractvalue %dx.types.Dimensions "+dims+", "+std::to_string(axis));};
                    const std::array<std::string,2> extents{dim(0),oneD?"1":dim(1)};
                    const auto levels=select(present,"i32",extract(emit,viewData,1),"1");
                    const auto minimum=emit("bitcast i32 "+extract(emit,viewData,0)+" to float");
                    const auto footprint=filterFootprint(emit,state,extents,dx,dy,levels,requestedLod,opcode==61?farg(10):"",
                        sampleClamp,minimum,false,false,false,true);
                    std::string weight=sparseOne;
                    for(unsigned axis=0;axis<(oneD?1u:2u);++axis){
                        const auto reduced=op("lshr","i32",extents[axis],footprint.firstMip);
                        const auto extent=select(op("icmp eq","i32",reduced,"0"),"i32","1",reduced);
                        weight=op("fmul","float",weight,axisInterior(state,axis,extent,uv[axis],footprint.linear));
                    }
                    const auto maxFilter=op("icmp ne","i32",op("and","i32",state.filter,"128"),"0");
                    replacement+="  br label "+adjustBlock+"\n"+adjustBlock.substr(1)+":\n";
                    interior=emit("phi float [ "+sparseOne+", "+borderBlock+" ], [ "+weight+", "+edgeBlock+" ]");
                    maximum=emit("phi i1 [ false, "+borderBlock+" ], [ "+maxFilter+", "+edgeBlock+" ]");
                }
                for(const auto &item:primary){
                    const auto lane=item.first;
                    if(lane==4){adjusted[lane]=item.second;continue;}
                    const auto other=emit("extractvalue "+call.type+" "+alternate+", "+std::to_string(lane));
                    const auto equal=emit(std::string(integer?"icmp eq ":"fcmp oeq ")+resultType+" "+item.second+", "+other);
                    const auto sourceChannel=gather(call)?args.back().substr(4):std::to_string(lane);
                    const auto shift=gather(call)?emit("mul i32 "+sourceChannel+", 3"):std::to_string(lane*3);
                    const auto shifted=emit("lshr i32 "+swizzle+", "+shift);
                    auto channel=emit("and i32 "+shifted+", 7");
                    if(integer)channel=emit("select i1 "+emit("and i1 "+stencil+", "+emit("icmp eq i32 "+channel+", 1"))+
                        ", i32 0, i32 "+channel);
                    const auto mapped=mappedBorderColor(color,channel,colorType);
                    std::string value;
                    if(integer){
                        auto upper=select(unsigned8,"i32","255",select(unsigned16,"i32","65535","-1"));
                        const auto alpha=emit("icmp eq i32 "+channel+", 3");
                        upper=select(packed,"i32",select(alpha,"i32","3","1023"),upper);
                        const auto unsignedColor=select(emit("icmp ugt i32 "+mapped+", "+upper),"i32",upper,mapped);
                        const auto signedLower=select(signed8,"i32","-128","-32768");
                        const auto signedUpper=select(signed8,"i32","127","32767");
                        const auto low=select(emit("icmp slt i32 "+mapped+", "+signedLower),"i32",signedLower,mapped);
                        const auto high=select(emit("icmp sgt i32 "+low+", "+signedUpper),"i32",signedUpper,low);
                        value=select(emit("or i1 "+signed8+", "+signed16),"i32",high,unsignedColor);
                        if(resultType=="i16")value=emit("trunc i32 "+value+" to i16");
                    }else{
                        const auto first=halfResult?emit("fpext half "+item.second+" to float"):item.second;
                        const auto second=halfResult?emit("fpext half "+other+" to float"):other;
                        const auto difference=emit("fsub float "+second+", "+first);
                        const auto negative=emit("fsub float "+first+", "+second);
                        const auto weight=emit("select i1 "+white+", float "+negative+", float "+difference);
                        const auto fromWhite=emit("fsub float "+mapped+", 1.000000e+00");
                        const auto delta=emit("select i1 "+white+", float "+fromWhite+", float "+mapped);
                        const auto weighted=emit("fadd float "+first+", "+emit("fmul float "+weight+", "+delta));
                        const auto low=emit("call float @dx.op.binary.f32(i32 35, float "+first+", float "+mapped+")");
                        const auto reduced=emit("call float @dx.op.binary.f32(i32 36, float "+second+", float "+low+")");
                        value=emit("select i1 "+reductionBorder+", float "+reduced+", float "+weighted);
                        if(halfResult)value=emit("fptrunc float "+value+" to half");
                        if(packedProjection){
                            const auto chooseWhite=emit("fcmp oeq float "+mapped+", 1.000000e+00");
                            const auto exact=emit("select i1 "+chooseWhite+", "+resultType+" "+other+", "+resultType+" "+item.second);
                            value=emit("select i1 "+packedOpaque+", "+resultType+" "+exact+", "+resultType+" "+value);
                        }
                    }
                    const auto correct=emit("and i1 "+enabled+", "+emit("xor i1 "+equal+", true"));
                    const auto ordinary=select(correct,resultType,value,item.second);
                    std::string edgeValue=item.second;
                    if(!interior.empty()){
                        const auto clamped=halfResult?emit("fpext half "+other+" to float"):other;
                        const auto high=binary(35,clamped,mapped);
                        const auto low=binary(36,clamped,mapped);
                        const auto partial=select(maximum,"float",high,low);
                        const auto outside=select(op("fcmp oeq","float",interior,sparseZero),"float",mapped,partial);
                        const auto result=select(op("fcmp oeq","float",interior,sparseOne),"float",clamped,outside);
                        edgeValue=halfResult?emit("fptrunc float "+result+" to half"):result;
                    }
                    adjusted[lane]=select(op("and","i1",edge,enabled),resultType,edgeValue,ordinary);
                }
                replacement+="  br label "+join+"\n";
                if(!packedProjection)replacement+=normal.substr(1)+":\n  br label "+join+"\n";
                replacement+=join.substr(1)+":\n";
                for(const auto &item:normalValues){
                    const auto type=item.first==4?std::string("i1"):resultType;
                    merged[item.first]=emit("phi "+type+" [ "+item.second+", "+normal+" ], [ "+
                        adjusted.at(item.first)+", "+adjustBlock+" ]");
                }
                auto lastBlock=join;
                if(pointReduction&&!emitPointReduction(join,flagValue,nullptr,merged,lastBlock))return false;
                finalBlocks[blocks.at(lineIndex)]=lastBlock;
            }
        }else{
            if(staticReduction){
                const auto normal=base+"reduction.normal";
                replacement+="  br label "+normal+"\n"+normal.substr(1)+":\n";
                replacement+=rawRender(call,args,call.result,true);
                for(const auto &use:sampleUses.at(lineIndex))if(!merged.count(use.lane))
                    merged.emplace(use.lane,sampleComponent(call.result,use.lane));
                std::string lastBlock;
                if(!emitPointReduction(normal,{},staticReduction,merged,lastBlock))return false;
                finalBlocks[blocks.at(lineIndex)]=lastBlock;
            }else if(packedStatic){
                const auto flagValue=borderFlag(emit);
                if(flagValue.empty())return false;
                const auto active=emit("icmp ne i32 "+emit("and i32 "+flagValue+", 2")+", 0");
                const auto normal=base+"normal",borderBlock=base+"border",join=base+"join";
                std::map<unsigned,std::string> normalValues,packedValues;
                replacement+="  br i1 "+active+", label "+borderBlock+", label "+normal+"\n"+normal.substr(1)+":\n";
                replacement+=rawRender(call,args,call.result,true);
                for(const auto &use:sampleUses.at(lineIndex))if(!normalValues.count(use.lane))
                    normalValues.emplace(use.lane,sampleComponent(call.result,use.lane));
                replacement+="  br label "+join+"\n"+borderBlock.substr(1)+":\n";
                const auto first=packedStatic->packedStaticRegister;
                const auto transparentSampler=companionHandle(emit,packedStaticSamplerSpace,first,1,std::to_string(first),
                    sampleBinding->resource.samplerType,false);
                const auto whiteSampler=companionHandle(emit,packedStaticSamplerSpace,first+1,1,std::to_string(first+1),
                    sampleBinding->resource.samplerType,false);
                if(transparentSampler.empty()||whiteSampler.empty())return false;
                auto selected=args;selected[2]="%dx.types.Handle "+transparentSampler;
                const auto transparent=base+"transparent",white=base+"white";
                replacement+=rawRender(call,selected,transparent,false);
                selected[2]="%dx.types.Handle "+whiteSampler;
                replacement+=rawRender(call,selected,white,false);
                const auto view=read(emit,metadata,metadata.address,15);
                const auto swizzle=extract(emit,view,2);
                for(const auto &item:normalValues){
                    const auto lane=item.first;
                    const auto a=sampleComponent(transparent,lane);
                    if(lane==4){packedValues[lane]=a;continue;}
                    const auto b=emit("extractvalue "+call.type+" "+white+", "+std::to_string(lane));
                    const auto shift=gather(call)?emit("mul i32 "+args.back().substr(4)+", 3"):std::to_string(lane*3);
                    const auto channel=emit("and i32 "+emit("lshr i32 "+swizzle+", "+shift)+", 7");
                    const auto chooseWhite=emit("and i1 "+viewPresent+", "+emit("icmp eq i32 "+channel+", 3"));
                    packedValues[lane]=emit("select i1 "+chooseWhite+", "+component+" "+b+", "+component+" "+a);
                }
                replacement+="  br label "+join+"\n"+join.substr(1)+":\n";
                for(const auto &item:normalValues){
                    const auto type=item.first==4?std::string("i1"):component;
                    merged[item.first]=emit("phi "+type+" [ "+item.second+", "+normal+" ], [ "+
                        packedValues.at(item.first)+", "+borderBlock+" ]");
                }
                finalBlocks[blocks.at(lineIndex)]=join;
            }else replacement+=rawRender(call,args,call.result,true);
        }
        if(clampSample){
            for(const auto &item:missingValues)if(!merged.count(item.first))
                merged.emplace(item.first,sampleComponent(call.result,item.first));
            const auto &block=blocks.at(lineIndex);
            const auto &incoming=customBorder||staticReduction||packedStatic?finalBlocks.at(block):viewBlock;
            replacement+="  br label "+viewJoin+"\n"+viewJoin.substr(1)+":\n";
            for(auto &item:merged){
                const auto type=item.first==4?std::string("i1"):component;
                item.second=emit("phi "+type+" [ "+item.second+", "+incoming+" ], [ "+missingValues.at(item.first)+", "+emptyBlock+" ]");
            }
            finalBlocks[block]=viewJoin;
        }
        if(!filteredMipSample(merged))return false;
        if(!merged.empty())for(const auto &use:sampleUses.at(lineIndex))if(merged.count(use.lane)){
            const auto &value=merged.at(use.lane);
            if(use.lane==4)rewriteStatus(use,value);
            else doc.lines[use.line]="  "+use.result+" = select i1 true, "+component+" "+value+", "+component+" "+value;
        }
        line=std::move(replacement);
    }
    if(!serial)return false;
    for(const auto &item:sparseStatusLines)doc.lines[item.first]=item.second;
    for(const auto index:originalPhis){
        const auto &item=blocks.at(index);
        auto &line=doc.lines[index];
        std::set<std::string> labels;
        rawReferences(line,[&](std::string_view ref){
            if(finalBlocks.count({item.first,std::string(ref)}))labels.emplace(ref);
        });
        for(const auto &label:labels){
            const auto &replacement=finalBlocks.at({item.first,label});
            std::size_t at=0;
            while((at=line.find(label,at))!=std::string::npos){
                const auto end=at+label.size();
                if(end==line.size()||!rawIdentifierChar(line[end])){line.replace(at,label.size(),replacement);at+=replacement.size();}
                else at=end;
            }
        }
    }
    std::vector<const CompanionBinding *> orderedSamplers;
    std::vector<std::pair<std::uint32_t,std::uint32_t>> orderedViews;
    for(const auto &item:companionIds)orderedSamplers.push_back(&item.second);
    for(const auto &item:metadataIds)orderedViews.emplace_back(item.second,item.first);
    std::sort(orderedSamplers.begin(),orderedSamplers.end(),[](auto a,auto b){return a->id<b->id;});
    std::sort(orderedViews.begin(),orderedViews.end());
    for(const auto *item:orderedSamplers){
        auto type=item->type;
        if(!resourceRangeType(type,item->count))return false;
        if(library){
            type.resize(type.size()-5);
            type+=libraryGlobal(3,item->id,type.substr(0,type.size()-2));
        }
        samplers.push_back(doc.add({"i32 "+std::to_string(item->id),type,
            "!\"ASB_BorderCompanion\"","i32 "+std::to_string(static_cast<std::int32_t>(item->space)),
            "i32 "+std::to_string(item->first),"i32 "+std::to_string(item->count),"i32 0","null"}));
    }
    if(!companionIds.empty()){
        if(resources[3]=="null"){resources[3]=doc.add(samplers);doc.set(names[0],resources);}
        else doc.set(resources[3],samplers);
    }
    std::map<std::uint32_t,Fields> addedCbvs;
    if(borderFlagId!=UINT32_MAX)
        addedCbvs.emplace(borderFlagId,Fields{"i32 "+std::to_string(borderFlagId),"%struct.ASB_BorderFlag* undef",
            "!\"ASB_BorderFlag\"","i32 -4","i32 0","i32 1",directUnclamped?"i32 8":"i32 4","null"});
    for(const auto &item:rootOffsetIds)
        addedCbvs.emplace(item.second,Fields{"i32 "+std::to_string(item.second),"%struct.ASB_SparseRootOffset* undef",
            "!\"ASB_SparseRootOffset\"","i32 -7","i32 "+std::to_string(item.first),"i32 1","i32 8","null"});
    if(!addedCbvs.empty()){
        for(auto &item:addedCbvs){
            if(library)item.second[1]="%struct.ASB_BorderFlag* "+libraryGlobal(2,item.first,"%struct.ASB_BorderFlag");
            cbvs.push_back(doc.add(item.second));
        }
        if(resources[2]=="null"){resources[2]=doc.add(cbvs);doc.set(names[0],resources);}
        else doc.set(resources[2],cbvs);
    }
    for(const auto &item:orderedViews)
        srvs.push_back(doc.add({"i32 "+std::to_string(item.first),library?
            "%struct.ByteAddressBuffer* "+libraryGlobal(0,item.first,"%struct.ByteAddressBuffer"):"%struct.ByteAddressBuffer* undef",
            "!\"ASB_MipMetadata\"","i32 -3","i32 "+std::to_string(item.second),"i32 1","i32 11","i32 0","null"}));
    for(const auto &item:sparseIds){
        std::string type="%struct.ByteAddressBuffer* undef";
        if(!resourceRangeType(type,sparseCompanionRange))return false;
        srvs.push_back(doc.add({"i32 "+std::to_string(item.second),std::move(type),
            "!\"ASB_SparseResidency\"","i32 -6","i32 "+std::to_string(item.first*sparseCompanionRange),
            "i32 "+std::to_string(sparseCompanionRange),"i32 11","i32 0","null"}));
    }
    for(const auto &item:rootMapIds)
        srvs.push_back(doc.add({"i32 "+std::to_string(item.second),"%struct.ByteAddressBuffer* undef",
            "!\"ASB_SparseRootMap\"","i32 -7","i32 "+std::to_string(item.first),"i32 1","i32 11","i32 0","null"}));
    if(!unclampedViewRows.empty()||!sparseIds.empty()||!rootMapIds.empty()){
        for(const auto &row:unclampedViewRows)srvs.push_back(doc.add(row));
        std::vector<std::pair<std::uint32_t,std::string>> ordered;
        ordered.reserve(srvs.size());
        for(const auto &ref:srvs){
            Fields row;std::uint32_t id=0;
            if(!doc.get(ref,row)||row.empty()||!value32(row[0],id))return false;
            ordered.emplace_back(id,ref);
        }
        std::sort(ordered.begin(),ordered.end());
        srvs.clear();
        for(const auto &item:ordered)srvs.push_back(item.second);
    }
    if(resources[0]=="null"){resources[0]=doc.add(srvs);doc.set(names[0],resources);}
    else doc.set(resources[0],srvs);
    Fields props;
    if(entry[4]!="null"&&!doc.get(entry[4],props))return false;
    if(props.size()%2)return false;
    std::uint64_t clearedFlags=sparse?((1ull<<12)|(1ull<<13)):0;
    if(expandedComparison)clearedFlags|=(1ull<<12)|(1ull<<37);
    if(multisample){
        bool advanced=false,writable=false;
        for(const auto &part:doc.lines)for(std::size_t offset=0;offset<part.size();){
            auto end=part.find('\n',offset);
            if(end==std::string::npos)end=part.size();
            RawCall call;std::uint32_t opcode=0;
            if(rawCall(std::string_view(part).substr(offset,end-offset),call)&&!call.args.empty()&&value32(call.args[0],opcode)){
                if(opcode==225){advanced=true;writable=true;}
                else if(opcode==223||opcode==224)advanced=true;
                else if(opcode==216&&call.args.size()==3){
                    Fields properties;std::uint32_t kind=0;
                    if(dataFields(call.args[2],"%dx.types.ResourceProperties ",properties)&&properties.size()==2&&
                        value32(properties[0],kind)&&(kind&4096u)&&((kind&255u)==3||(kind&255u)==8))writable=true;
                }else{
                    const auto dynamic=[&](std::size_t first){
                        return call.args.size()>=first+3&&std::any_of(call.args.begin()+first,call.args.begin()+first+3,
                            [](const auto &arg){return begins(arg,"i32 %");});
                    };
                    if((opcode==66&&dynamic(6))||
                        (((opcode>=60&&opcode<=65)||opcode==254||opcode==255)&&dynamic(7)))advanced=true;
                }
            }
            offset=end+1;
        }
        if(!advanced)clearedFlags|=1ull<<34;
        if(!writable)clearedFlags|=1ull<<35;
    }
    bool foundFlags=false;
    for(std::size_t i=0;i<props.size();i+=2){
        std::uint32_t tag=0;if(!value32(props[i],tag))return false;
        if(tag)continue;
        std::uint64_t flags=0;if(!value64(props[i+1],flags))return false;
        props[i+1]="i64 "+std::to_string((flags&~clearedFlags)|(1ull<<4));foundFlags=true;break;
    }
    if(!foundFlags)props.insert(props.begin(),{"i32 0","i64 16"});
    if(entry[4]=="null")entry[4]=doc.add(props);else doc.set(entry[4],props);
    doc.set(entries[0],entry);
    if(comparisonDerivativeLayout){
        bool flatId=false,groupId=false;
        if(!projectComputeDerivativeLayout(doc,prefix,serial,flatId,groupId))return false;
        if(flatId)declarations.insert("declare i32 @dx.op.flattenedThreadIdInGroup.i32(i32)");
        if(groupId)declarations.insert("declare i32 @dx.op.groupId.i32(i32, i32)");
    }
    if(original.find("!\"dxbc2dxil ")!=std::string_view::npos&&!normalizeLegacyModule(doc))return false;
    std::string types;
    if(companionIds.count({samplerCompanionSpace,directSamplerMetadataRegister*companionCount}))
        types+=directSamplerType+" = type { i32 }\n";
    if(feedback){
        types+="%struct.ASB_FeedbackRW2D = type { i32 }\n%struct.ASB_FeedbackRW2DArray = type { i32 }\n";
    }
    if(declarations.count("declare %dx.types.Dimensions @dx.op.getDimensions(i32, %dx.types.Handle, i32)")&&original.find("%dx.types.Dimensions = type")==std::string_view::npos)
        types+="%dx.types.Dimensions = type { i32, i32, i32, i32 }\n";
    const bool bindingCalls=std::any_of(doc.lines.begin(),doc.lines.end(),[](const auto &line){
        return rawCode(line).find("@dx.op.createHandleFromBinding(")!=std::string_view::npos;
    });
    if(bindingCalls){
        if(original.find("%dx.types.ResBind = type")==std::string_view::npos)
            types+="%dx.types.ResBind = type { i32, i32, i32, i8 }\n";
        declarations.insert("declare %dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1)");
    }
    if(original.find("%struct.ByteAddressBuffer = type")==std::string_view::npos)
        types+="%struct.ByteAddressBuffer = type { i32 }\n";
    if(original.find("%dx.types.ResRet.i32 = type")==std::string_view::npos)
        types+="%dx.types.ResRet.i32 = type { i32, i32, i32, i32, i32 }\n";
    if(borderFlagId!=UINT32_MAX)types+="%struct.ASB_BorderFlag = type { i32 }\n";
    if(!rootOffsetIds.empty())types+="%struct.ASB_SparseRootOffset = type { i32, i32 }\n";
    if((borderFlagId!=UINT32_MAX||!rootOffsetIds.empty())&&original.find("%dx.types.CBufRet.i32 = type")==std::string_view::npos)
        types+="%dx.types.CBufRet.i32 = type { i32, i32, i32, i32 }\n";
    if(minor>=2&&original.find("@dx.op.rawBufferLoad.i32(")==std::string_view::npos)
        declarations.insert("declare %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32, %dx.types.Handle, i32, i32, i8, i32)");
    if(minor<2&&original.find("@dx.op.bufferLoad.i32(")==std::string_view::npos)
        declarations.insert("declare %dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32, %dx.types.Handle, i32, i32)");
    for(const auto &item:libraryGlobals)types+=item.first+" = external constant "+item.second+", align 4\n";
    bool typesWritten=false,declsWritten=false;
    for(const auto &line:doc.lines){
        auto text=trim(line);
        if(!typesWritten&&(begins(text,"define ")||begins(text,"declare ")||begins(text,"@"))){variant+=types;typesWritten=true;}
        if(!declsWritten&&(begins(text,"attributes #")||begins(text,"!"))){
            for(const auto &decl:declarations){
                const auto symbol=decl.find('@'),end=decl.find('(',symbol);
                if(original.find(decl.substr(symbol,end-symbol+1))==std::string_view::npos)variant+=decl+"\n";
            }
            declsWritten=true;
        }
        if(feedback&&begins(text,"declare void @dx.op.writeSamplerFeedback"))continue;
        if(multisample&&begins(text,"declare void @dx.op.textureStoreSample."))continue;
        if(expandedComparison&&(begins(text,"declare %dx.types.ResRet.f32 @dx.op.sampleCmpGrad.")||
            begins(text,"declare %dx.types.ResRet.f32 @dx.op.sampleCmpBias.")||
            begins(text,"declare %dx.types.ResRet.f16 @dx.op.sampleCmpGrad.")||
            begins(text,"declare %dx.types.ResRet.f16 @dx.op.sampleCmpBias.")))continue;
        if(begins(text,"!dx.rootSignature = "))continue;
        variant+=line+"\n";
    }
    return typesWritten&&declsWritten;
}

bool legalizeComputeLodModule(std::string_view original,const std::vector<std::uint64_t> &samplers,
    std::string &variant)
{
    variant.clear();
    if(samplers.empty()||original.find("@dx.op.calculateLOD.f32")==std::string_view::npos)return false;
    ModuleText doc(original);
    std::map<std::string,std::uint64_t> bindings,annotatedSamplers;
    std::map<std::string,unsigned> textures;
    std::string prefix="asb.lod.";
    while(original.find(prefix)!=std::string_view::npos)prefix+="x";
    std::size_t serial=0;
    auto fields=[](std::string_view arg,std::string_view type,Fields &values){
        return begins(arg,type)&&tuple("!"+std::string(trim(arg.substr(type.size()))),values);
    };
    auto handle=[](std::string_view arg){
        constexpr std::string_view type="%dx.types.Handle ";
        return begins(arg,type)?std::string(trim(arg.substr(type.size()))):std::string{};
    };
    for(auto &line:doc.lines){
        const auto code=rawCode(line);
        if(begins(code,"define ")||code=="}"){
            bindings.clear();annotatedSamplers.clear();textures.clear();continue;
        }
        RawCall call;std::uint32_t op=0;
        if(!rawCall(line,call)||call.result.empty()||call.args.empty()||!value32(call.args[0],op))continue;
        const auto &args=call.args;
        if(op==217&&call.name=="@dx.op.createHandleFromBinding"&&args.size()==4&&args[3]=="i1 false"){
            Fields binding;std::uint32_t lower=0,upper=0,space=0,kind=0,index=0;
            if(fields(args[1],"%dx.types.ResBind ",binding)&&binding.size()==4&&
                value32(binding[0],lower)&&value32(binding[1],upper)&&value32(binding[2],space)&&
                value8(binding[3],kind)&&kind==3&&value32(args[2],index)&&index>=lower&&index<=upper){
                const auto key=(std::uint64_t(space)<<32)|index;
                if(std::find(samplers.begin(),samplers.end(),key)!=samplers.end())bindings.emplace(call.result,key);
            }
        }else if(op==216&&call.name=="@dx.op.annotateHandle"&&args.size()==3){
            Fields props;std::uint32_t kind=0,extra=0;
            if(!fields(args[2],"%dx.types.ResourceProperties ",props)||props.size()!=2||
                !value32(props[0],kind)||!value32(props[1],extra))continue;
            if(kind==14&&extra==0){
                auto it=bindings.find(handle(args[1]));
                if(it!=bindings.end())annotatedSamplers.emplace(call.result,it->second);
            }else if(!(kind&0x1000u)){
                const auto resource=kind&255u;
                const unsigned count=resource==1||resource==6?1:resource==2||resource==7?2:resource==4?3:0;
                if(count)textures.emplace(call.result,count);
            }
        }else if(op==81&&call.name=="@dx.op.calculateLOD.f32"&&call.type=="float"&&args.size()==7&&
            args[6]=="i1 false"&&(call.suffix.empty()||begins(call.suffix,","))){
            const auto tex=textures.find(handle(args[1]));
            if(tex==textures.end()||!annotatedSamplers.count(handle(args[2])))continue;
            bool valid=true;
            for(unsigned i=0;i<tex->second;++i)valid&=begins(args[3+i],"float ")&&args[3+i]!="float undef";
            if(!valid)continue;
            const auto tag="%"+prefix+std::to_string(serial++)+".";
            std::string replacement;
            unsigned n=0;
            auto emit=[&](std::string rhs){
                const auto name=tag+std::to_string(n++);
                replacement+="  "+name+" = "+rhs+"\n";
                return name;
            };
            auto math=[&](const char *instruction,const std::string &a,const std::string &b){
                return emit(std::string(instruction)+" float "+a+", "+b);
            };
            auto unary=[&](unsigned opcode,const std::string &a){
                return emit("call float @dx.op.unary.f32(i32 "+std::to_string(opcode)+", float "+a+")");
            };
            auto binary=[&](unsigned opcode,const std::string &a,const std::string &b){
                return emit("call float @dx.op.binary.f32(i32 "+std::to_string(opcode)+", float "+a+", float "+b+")");
            };
            const std::string zero="0.000000e+00",one="1.000000e+00",half="5.000000e-01",
                inf="0x7FF0000000000000",negativeInf="0xFFF0000000000000";
            const auto dimensions=emit("call %dx.types.Dimensions @dx.op.getDimensions(i32 72, "+args[1]+", i32 0)");
            std::array<std::string,3> x,y,sizes;
            std::string scale=zero,nonNull="true";
            for(unsigned i=0;i<tex->second;++i){
                const auto dim=emit("extractvalue %dx.types.Dimensions "+dimensions+", "+std::to_string(i));
                const auto positive=emit("icmp ne i32 "+dim+", 0");
                nonNull=emit("and i1 "+nonNull+", "+positive);
                sizes[i]=emit("uitofp i32 "+dim+" to float");
                const auto coord=std::string(trim(std::string_view(args[3+i]).substr(6)));
                x[i]=unary(83,coord);y[i]=unary(84,coord);
                scale=binary(35,scale,binary(35,unary(6,x[i]),unary(6,y[i])));
            }
            const auto nonzero=math("fcmp ogt",scale,zero);
            const auto finite=math("fcmp olt",scale,inf);
            const auto normal=emit("and i1 "+nonzero+", "+finite);
            const auto safe=emit("select i1 "+normal+", float "+scale+", float "+one);
            std::string a=zero,b=zero,c=zero;
            for(unsigned i=0;i<tex->second;++i){
                const auto dx=math("fmul",math("fdiv",x[i],safe),sizes[i]);
                const auto dy=math("fmul",math("fdiv",y[i],safe),sizes[i]);
                a=math("fadd",a,math("fmul",dx,dx));
                b=math("fadd",b,math("fmul",dx,dy));
                c=math("fadd",c,math("fmul",dy,dy));
            }
            const auto longest=binary(35,a,c);
            const auto twiceB=math("fadd",b,b),difference=math("fsub",a,c);
            const auto discriminant=math("fadd",math("fmul",difference,difference),math("fmul",twiceB,twiceB));
            const auto determinant=math("fsub",math("fmul",a,c),math("fmul",b,b));
            const auto independent=math("fcmp ogt",determinant,zero);
            const auto axis=math("fmul",half,math("fadd",math("fadd",a,c),unary(24,discriminant)));
            const auto major=emit("select i1 "+independent+", float "+axis+", float "+longest);
            const auto hasFootprint=math("fcmp ogt",major,zero);
            const auto logInput=emit("select i1 "+hasFootprint+", float "+major+", float "+one);
            const auto lod=math("fadd",unary(23,safe),math("fmul",half,unary(23,logInput)));
            const auto nonempty=emit("and i1 "+hasFootprint+", "+nonzero);
            const auto footprint=emit("select i1 "+nonempty+", float "+lod+", float "+negativeInf);
            const auto result=emit("select i1 "+finite+", float "+footprint+", float "+scale);
            replacement+="  "+call.result+" = select i1 "+nonNull+", float "+result+", float "+zero+call.suffix;
            line=std::move(replacement);
        }
    }
    if(!serial)return false;
    bool flatId=false,groupId=false;
    if(!projectComputeDerivativeLayout(doc,prefix,serial,flatId,groupId))return false;
    auto used=[&](std::string_view name){
        return std::any_of(doc.lines.begin(),doc.lines.end(),[&](const std::string &line){
            const auto code=rawCode(line);
            return !begins(code,"declare ")&&code.find(name)!=std::string_view::npos;
        });
    };
    const bool remaining=used("@dx.op.calculateLOD.f32(");
    const bool threadId=used("@dx.op.threadId.i32("),threadInGroup=used("@dx.op.threadIdInGroup.i32(");
    bool types=false,declarations=false;
    for(const auto &line:doc.lines){
        const auto code=rawCode(line);
        if(!remaining&&begins(code,"declare float @dx.op.calculateLOD.f32("))continue;
        if(!threadId&&begins(code,"declare i32 @dx.op.threadId.i32("))continue;
        if(!threadInGroup&&begins(code,"declare i32 @dx.op.threadIdInGroup.i32("))continue;
        if(!types&&begins(code,"define ")){
            if(original.find("%dx.types.Dimensions = type")==std::string_view::npos)
                variant+="%dx.types.Dimensions = type { i32, i32, i32, i32 }\n";
            types=true;
        }
        if(!declarations&&(begins(code,"attributes #")||begins(code,"!"))){
            if(original.find("declare %dx.types.Dimensions @dx.op.getDimensions(")==std::string_view::npos)
                variant+="declare %dx.types.Dimensions @dx.op.getDimensions(i32, %dx.types.Handle, i32) nounwind readonly\n";
            if(original.find("declare float @dx.op.unary.f32(")==std::string_view::npos)
                variant+="declare float @dx.op.unary.f32(i32, float) nounwind readnone\n";
            if(original.find("declare float @dx.op.binary.f32(")==std::string_view::npos)
                variant+="declare float @dx.op.binary.f32(i32, float, float) nounwind readnone\n";
            if(flatId&&original.find("declare i32 @dx.op.flattenedThreadIdInGroup.i32(")==std::string_view::npos)
                variant+="declare i32 @dx.op.flattenedThreadIdInGroup.i32(i32) nounwind readnone\n";
            if(groupId&&original.find("declare i32 @dx.op.groupId.i32(")==std::string_view::npos)
                variant+="declare i32 @dx.op.groupId.i32(i32, i32) nounwind readnone\n";
            declarations=true;
        }
        variant+=line+"\n";
    }
    return types&&declarations;
}


bool legalizeAtomic64Module(std::string_view original,ShaderStage stage,std::string &variant,bool &deviceLock)
{
    variant.clear();deviceLock=false;
    if(original.find("@dx.op.atomicBinOp.i64")==std::string_view::npos&&
        original.find("@dx.op.atomicCompareExchange.i64")==std::string_view::npos&&
        original.find("atomicrmw")==std::string_view::npos&&original.find("cmpxchg")==std::string_view::npos)return false;
    ModuleText doc(original);
    Fields entryNames,entry,resourceNames,resources,model;
    Fields modelReference;
    const bool library=doc.get("!dx.shaderModel",modelReference)&&modelReference.size()==1&&
        doc.get(modelReference[0],model)&&model.size()==3&&model[0]=="!\"lib\"";
    if(!doc.get("!dx.entryPoints",entryNames)||entryNames.empty()||(!library&&entryNames.size()!=1)||
        !doc.get(entryNames[0],entry)||entry.size()!=5||(library&&entry[0]!="null"))return false;
    if(library)for(std::size_t i=1;i<entryNames.size();++i){
        Fields exported,properties;
        if(!doc.get(entryNames[i],exported)||exported.size()!=5)return false;
        if(exported[4]=="null")continue;
        if(!doc.get(exported[4],properties)||properties.size()%2)return false;
        for(std::size_t p=0;p<properties.size();p+=2){
            std::uint32_t tag=0,kind=0;
            if(!value32(properties[p],tag))return false;
            if(tag==8&&(!value32(properties[p+1],kind)||kind<7||kind>12))return false;
        }
    }
    enum Kind:unsigned { Raw=11,Structured=12,TypedBuffer=10,Texture1D=1,Texture2D=2,Texture3D=4,
        Texture1DArray=6,Texture2DArray=7,Group=32 };
    constexpr unsigned compare=9;
    std::map<std::string,std::uint32_t> handles;
    std::map<std::string,std::set<std::string>> uniformBindings,uniformHandles;
    std::map<std::string,std::map<std::string,std::uint32_t>> libraryHandles;
    std::string function;
    for(const auto &line:doc.lines){
        const auto code=rawCode(line);
        if(begins(code,"define "))function=std::string(code);
        RawCall call;
        if(!rawCall(line,call))continue;
        std::uint32_t descriptorIndex=0;
        if(!library&&call.name=="@dx.op.createHandleFromBinding"&&call.args.size()==4&&
            call.args[3]=="i1 false"&&value32(call.args[2],descriptorIndex))
            uniformBindings[function].insert(call.result);
        if(call.name!="@dx.op.annotateHandle"||call.args.size()!=3)continue;
        constexpr std::string_view handleType="%dx.types.Handle ";
        if(!library&&begins(call.args[1],handleType)&&uniformBindings[function].count(call.args[1].substr(handleType.size())))
            uniformHandles[function].insert(call.result);
        const auto &props=call.args[2];
        constexpr std::string_view prefix="%dx.types.ResourceProperties { ";
        Fields values;
        std::uint32_t flags=0;
        if(begins(props,prefix)&&props.back()=='}'&&tuple("!{"+props.substr(prefix.size(),props.size()-prefix.size()-1)+"}",values)&&
            values.size()==2&&value32(values[0],flags)&&(flags&0x1000))
            (library?libraryHandles[function]:handles).emplace(call.result,flags&255);
    }
    std::string prefix="asb.atomic64";
    while(original.find(prefix)!=std::string_view::npos)prefix+='x';
    const auto lockGlobal="@"+prefix+".groupLock",lockType="%"+prefix+".DeviceLock",libraryLock="@"+prefix+".lock";
    std::map<std::tuple<unsigned,unsigned,bool>,std::string> helpers;
    std::map<std::string,std::string> compareResults;
    bool group=false,device=false,uniformOperations=false;
    auto helper=[&](unsigned kind,unsigned op,bool uniform=false)->std::string{
        const auto key=std::make_tuple(kind,op,uniform);
        if(const auto found=helpers.find(key);found!=helpers.end())return found->second;
        const auto name="@"+prefix+"."+std::to_string(kind)+"."+std::to_string(op)+(uniform?".uniform":"");
        helpers.emplace(key,name);return name;
    };
    function.clear();
    for(auto &line:doc.lines){
        const auto code=rawCode(line);
        if(begins(code,"define "))function=std::string(code);
        RawCall call;
        if(rawCall(line,call)&&(call.name=="@dx.op.atomicBinOp.i64"||call.name=="@dx.op.atomicCompareExchange.i64")){
            const bool cmp=call.name=="@dx.op.atomicCompareExchange.i64";
            std::uint32_t op=compare;
            if(call.args.size()!=7||call.result.empty()||(!cmp&&(!value32(call.args[2],op)||op>=compare)))return false;
            constexpr std::string_view handleType="%dx.types.Handle ";
            if(!begins(call.args[1],handleType))return false;
            const auto &bindings=library?libraryHandles[function]:handles;
            const auto it=bindings.find(call.args[1].substr(handleType.size()));
            if(it==bindings.end())return false;
            const auto kind=it->second;
            if(kind!=Raw&&kind!=Structured&&kind!=TypedBuffer&&kind!=Texture1D&&kind!=Texture2D&&kind!=Texture3D&&
                kind!=Texture1DArray&&kind!=Texture2DArray)return false;
            const unsigned base=cmp?2:3;
            bool uniform=!library&&stage!=ShaderStage::Fragment&&uniformHandles[function].count(it->first);
            const unsigned coordinates=kind==Raw||kind==TypedBuffer||kind==Texture1D?1u:
                kind==Structured||kind==Texture2D||kind==Texture1DArray?2u:3u;
            for(unsigned i=0;uniform&&i<coordinates;++i){
                std::uint32_t coordinate=0;uniform=value32(call.args[base+i],coordinate);
            }
            uniformOperations|=uniform;
            line="  "+call.result+" = call i64 "+helper(kind,op,uniform)+"("+call.args[1]+", "+call.args[base]+", "+
                call.args[base+1]+", "+call.args[base+2]+", "+call.args[6]+(cmp?", "+call.args[5]:"")+")";
            device=true;continue;
        }
        const auto equal=code.find(" = ");
        if(equal==std::string_view::npos)continue;
        auto rhs=code.substr(equal+3);
        const bool cmp=begins(rhs,"cmpxchg ");
        if(!cmp&&!begins(rhs,"atomicrmw "))continue;
        rhs.remove_prefix(cmp?8:10);
        unsigned op=compare;
        if(begins(rhs,"weak "))rhs.remove_prefix(5);
        if(begins(rhs,"volatile "))rhs.remove_prefix(9);
        std::string_view operation;
        if(!cmp){
            const auto split=rhs.find(' ');if(split==std::string_view::npos)return false;
            operation=rhs.substr(0,split);rhs.remove_prefix(split+1);
        }
        if(!begins(rhs,"i64 addrspace(3)* "))continue;
        if(!cmp){
            constexpr std::array<std::string_view,9> names{{"add","and","or","xor","min","max","umin","umax","xchg"}};
            const auto it=std::find(names.begin(),names.end(),operation);
            if(it==names.end())return false;
            op=static_cast<unsigned>(it-names.begin());
        }
        if(library||(stage!=ShaderStage::Compute&&stage!=ShaderStage::Mesh&&stage!=ShaderStage::Amplification))return false;
        Fields args;if(!tuple("!{"+std::string(rhs)+"}",args)||args.size()!=(cmp?3u:2u))return false;
        auto &last=args.back();const auto space=last.find(' ',4);
        if(space==std::string::npos)return false;last.resize(space);
        if(!begins(last,"i64 ")||(cmp&&!begins(args[1],"i64 ")))return false;
        const auto result=std::string(code.substr(0,equal));
        if(cmp)compareResults.emplace(result,args[1].substr(4));
        line="  "+result+" = call i64 "+helper(Group,op)+"("+args[0]+", "+last+(cmp?", "+args[1]:"")+")";
        group=true;
    }
    if(helpers.empty())return false;
    if(!compareResults.empty())for(auto &line:doc.lines){
        const auto code=rawCode(line);const auto equal=code.find(" = ");
        if(equal!=std::string_view::npos&&compareResults.count(std::string(code.substr(0,equal))))continue;
        std::string used;
        bool multiple=false;
        rawReferences(line,[&](std::string_view ref){
            if(!compareResults.count(std::string(ref)))return;
            if(!used.empty()&&used!=ref)multiple=true;
            used=ref;
        });
        if(multiple)return false;
        if(used.empty())continue;
        RawCall source;source.type="{ i64, i1 }";source.result=used;
        std::string result;unsigned lane=0;
        if(!rawExtract(line,source,result,lane)||lane>1)return false;
        line="  "+result+(lane?" = icmp eq i64 "+used+", "+compareResults.at(used):
            " = select i1 true, i64 "+used+", i64 "+used);
    }
    Fields entryProperties;
    if(entry[4]!="null"&&!doc.get(entry[4],entryProperties))return false;
    if(entryProperties.size()%2)return false;
    std::uint64_t required=(1ull<<19)|(1ull<<20);
    if(device)required|=1ull<<4;
    if(device&&stage!=ShaderStage::Compute&&stage!=ShaderStage::Fragment&&stage!=ShaderStage::Mesh&&stage!=ShaderStage::Amplification)
        required|=1ull<<16;
    constexpr std::uint64_t obsolete=(1ull<<27)|(1ull<<28)|(1ull<<32);
    bool present=false;
    for(std::size_t i=0;i<entryProperties.size();i+=2){
        std::uint32_t tag=0;if(!value32(entryProperties[i],tag))return false;
        if(tag)continue;
        std::uint64_t flags=0;if(!value64(entryProperties[i+1],flags))return false;
        entryProperties[i+1]="i64 "+std::to_string((flags&~obsolete)|required);present=true;
        break;
    }
    if(!present)entryProperties.insert(entryProperties.begin(),{"i32 0","i64 "+std::to_string(required)});
    if(entry[4]=="null")entry[4]=doc.add(entryProperties);else doc.set(entry[4],entryProperties);
    doc.set(entryNames[0],entry);
    const auto lockSpace=std::to_string(static_cast<std::int32_t>(atomic64LockSpace));
    if(device){
        std::string resourceNode;
        if(doc.has("!dx.resources")){
            if(!doc.get("!dx.resources",resourceNames)||resourceNames.size()!=1||
                !doc.get(resourceNames[0],resources)||resources.size()!=4)return false;
            resourceNode=resourceNames[0];
        }else resources={"null","null","null","null"};
        Fields uavs;
        if(resources[1]!="null"&&!doc.get(resources[1],uavs))return false;
        std::uint32_t nextId=0;
        for(const auto &item:uavs){
            Fields row;std::uint32_t id=0;
            if(!doc.get(item,row)||row.size()<11||!value32(row[0],id)||id==UINT32_MAX)return false;
            nextId=std::max(nextId,id+1);row[7]="i1 true";
            if(row[10]!="null"){
                Fields properties,projected;
                if(!doc.get(row[10],properties)||properties.size()%2)return false;
                for(std::size_t i=0;i<properties.size();i+=2){
                    std::uint32_t tag=0;if(!value32(properties[i],tag))return false;
                    if(tag!=3){projected.push_back(properties[i]);projected.push_back(properties[i+1]);}
                }
                if(projected!=properties)row[10]=projected.empty()?"null":doc.add(projected);
            }
            doc.set(item,row);
        }
        const auto lockResource=library?lockType+"* bitcast (%dx.types.Handle* "+libraryLock+" to "+lockType+"*)":lockType+"* undef";
        uavs.push_back(doc.add({"i32 "+std::to_string(nextId),lockResource,"!\"ASB_Atomic64Lock\"",
            "i32 "+lockSpace,"i32 0","i32 1","i32 11","i1 true","i1 false","i1 false","null"}));
        if(resources[1]=="null")resources[1]=doc.add(uavs);else doc.set(resources[1],uavs);
        if(resourceNode.empty()){
            resourceNode=doc.add(resources);doc.set("!dx.resources",{resourceNode});
        }else doc.set(resourceNode,resources);
        entry[3]=resourceNode;doc.set(entryNames[0],entry);
        function.clear();
        for(auto &line:doc.lines){
            const auto code=rawCode(line);
            if(library&&begins(code,"define "))function=std::string(code);
            RawCall call;
            if(!rawCall(line,call)||call.name!="@dx.op.annotateHandle"||
                !(library?libraryHandles[function]:handles).count(call.result))continue;
            constexpr std::string_view start="%dx.types.ResourceProperties { ";
            const auto &props=call.args[2];Fields values;std::uint32_t flags=0;
            if(!begins(props,start)||!tuple("!{"+props.substr(start.size(),props.size()-start.size()-1)+"}",values)||
                values.size()!=2||!value32(values[0],flags))return false;
            call.args[2]="%dx.types.ResourceProperties { i32 "+std::to_string(flags|0x4000u)+", "+values[1]+" }";
            line=rawRender(call,call.args,call.result,true);
        }
    }
    std::string globals,definitions,declarations;
    auto decl=[&](std::string_view name,std::string_view signature){
        if(original.find(std::string(name)+"(")==std::string_view::npos)declarations+="declare "+std::string(signature)+"\n";
    };
    if(group)globals+=lockGlobal+" = external addrspace(3) global i32, align 4\n";
    if(device){
        globals+=lockType+" = type { i32 }\n";
        if(library)globals+=libraryLock+" = external constant %dx.types.Handle\n";
        if(original.find("%dx.types.ResBind = type")==std::string_view::npos)globals+="%dx.types.ResBind = type { i32, i32, i32, i8 }\n";
        if(original.find("%dx.types.ResourceProperties = type")==std::string_view::npos)globals+="%dx.types.ResourceProperties = type { i32, i32 }\n";
        if(original.find("%dx.types.ResRet.i64 = type")==std::string_view::npos)globals+="%dx.types.ResRet.i64 = type { i64, i64, i64, i64, i32 }\n";
        if(original.find("%dx.types.ResRet.i32 = type")==std::string_view::npos)globals+="%dx.types.ResRet.i32 = type { i32, i32, i32, i32, i32 }\n";
        if(library)decl("@dx.op.createHandleForLib.dx.types.Handle","%dx.types.Handle @dx.op.createHandleForLib.dx.types.Handle(i32, %dx.types.Handle) nounwind readnone");
        else decl("@dx.op.createHandleFromBinding","%dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1) nounwind readnone");
        decl("@dx.op.annotateHandle","%dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties) nounwind readnone");
        decl("@dx.op.atomicBinOp.i32","i32 @dx.op.atomicBinOp.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32) nounwind");
        decl("@dx.op.rawBufferLoad.i64","%dx.types.ResRet.i64 @dx.op.rawBufferLoad.i64(i32, %dx.types.Handle, i32, i32, i8, i32) nounwind readonly");
        decl("@dx.op.rawBufferStore.i64","void @dx.op.rawBufferStore.i64(i32, %dx.types.Handle, i32, i32, i64, i64, i64, i64, i8, i32) nounwind");
        decl("@dx.op.bufferLoad.i32","%dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32, %dx.types.Handle, i32, i32) nounwind readonly");
        decl("@dx.op.bufferStore.i32","void @dx.op.bufferStore.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i8) nounwind");
        decl("@dx.op.textureLoad.i32","%dx.types.ResRet.i32 @dx.op.textureLoad.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i32) nounwind readonly");
        decl("@dx.op.textureStore.i32","void @dx.op.textureStore.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i32, i8) nounwind");
    }
    decl("@dx.op.barrier","void @dx.op.barrier(i32, i32) noduplicate nounwind");
    decl("@dx.op.waveAnyTrue","i1 @dx.op.waveAnyTrue(i32, i1) convergent nounwind");
    if(library)decl("@dx.op.atomicCompareExchange.i32","i32 @dx.op.atomicCompareExchange.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32) nounwind");
    else{
        decl("@dx.op.waveGetLaneIndex","i32 @dx.op.waveGetLaneIndex(i32) nounwind readnone");
        decl("@dx.op.waveActiveOp.i32","i32 @dx.op.waveActiveOp.i32(i32, i32, i8, i8) convergent nounwind");
    }
    if(uniformOperations)decl("@dx.op.waveReadLaneAt.i32","i32 @dx.op.waveReadLaneAt.i32(i32, i32, i32) convergent nounwind");
    if(stage==ShaderStage::Fragment)decl("@dx.op.isHelperLane.i1","i1 @dx.op.isHelperLane.i1(i32) nounwind");
    for(const auto &[key,name]:helpers){
        const auto [kind,op,uniform]=key;
        const bool shared=kind==Group,cmp=op==compare;
        definitions+="define internal i64 "+name+"("+
            (shared?"i64 addrspace(3)* %ptr":"%dx.types.Handle %resource, i32 %x, i32 %y, i32 %z")+
            ", i64 %input"+(cmp?", i64 %compare":"")+") alwaysinline {\nentry:\n";
        if(!shared){
            if(library)definitions+="  %declared = load %dx.types.Handle, %dx.types.Handle* "+libraryLock+"\n"
                "  %rawlock = call %dx.types.Handle @dx.op.createHandleForLib.dx.types.Handle(i32 160, %dx.types.Handle %declared)\n";
            else definitions+="  %rawlock = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 0, i32 0, i32 "+
                lockSpace+", i8 1 }, i32 0, i1 false)\n";
            definitions+="  %lock = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %rawlock, %dx.types.ResourceProperties { i32 20491, i32 0 })\n";
        }
        std::string load,store;
        atomic64Access(kind,load,store);
        emitAtomic64Loop(definitions,op,stage==ShaderStage::Fragment,shared?std::string_view(lockGlobal):std::string_view{},load,store,uniform,library);
    }
    const auto entryAt=entry[0].find('@');
    if(group&&entryAt==std::string::npos)return false;
    const auto groupEntry=group?entry[0].substr(entryAt)+"(":std::string{};
    bool initial=false,addedGlobals=false,addedDefinitions=false;
    for(const auto &line:doc.lines){
        const auto code=rawCode(line);
        if(!addedGlobals&&(begins(code,"define ")||begins(code,"declare "))){variant+=globals;addedGlobals=true;}
        if(!addedDefinitions&&(begins(code,"declare ")||begins(code,"attributes ")||begins(code,"!llvm.ident"))){
            variant+=definitions+declarations;addedDefinitions=true;
        }
        if(begins(code,"declare i64 @dx.op.atomicBinOp.i64(")||begins(code,"declare i64 @dx.op.atomicCompareExchange.i64("))continue;
        variant+=line;variant+='\n';
        if(group&&!initial&&begins(code,"define ")&&code.find(groupEntry)!=std::string_view::npos){
            variant+="  %"+prefix+".initialize = atomicrmw xchg i32 addrspace(3)* "+lockGlobal+", i32 0 seq_cst\n"
                "  call void @dx.op.barrier(i32 80, i32 9)\n";
            initial=true;
        }
    }
    deviceLock=device;
    return addedGlobals&&addedDefinitions&&(!group||initial);
}

bool legalizeRawGatherModule(std::string_view original,std::string &variant)
{
    variant.clear();
    if(original.find("@dx.op.textureGatherRaw.")==std::string_view::npos)return false;
    ModuleText doc(original);
    std::string prefix="asb.gather.raw.";
    while(original.find(prefix)!=std::string_view::npos)prefix+="x";
    std::map<std::size_t,std::string> edits;
    std::set<std::string> gatherTypes;
    std::set<std::string> rawDeclarations;
    std::size_t serial=0;
    for(std::size_t begin=0;begin<doc.lines.size();++begin){
        if(!begins(trim(doc.lines[begin]),"define "))continue;
        std::size_t end=begin+1;
        while(end<doc.lines.size()&&trim(doc.lines[end])!="}")++end;
        if(end==doc.lines.size())return false;
        std::map<std::string,std::pair<std::size_t,RawCall>,std::less<>> raw64;
        for(std::size_t i=begin+1;i<end;++i){
            RawCall c;std::uint32_t opcode=0;
            if(!rawCall(doc.lines[i],c)||!begins(c.name,"@dx.op.textureGatherRaw."))continue;
            if(c.args.size()!=9||c.result.empty()||!value32(c.args[0],opcode)||opcode!=223)return false;
            const auto scalar=c.name.substr(c.name.rfind('.')+1);
            if((scalar!="i16"&&scalar!="i32"&&scalar!="i64")||c.type!="%dx.types.ResRet."+scalar)return false;
            rawDeclarations.insert(c.name);
            if(scalar=="i64"){raw64.emplace(c.result,std::make_pair(i,c));continue;}
            c.name="@dx.op.textureGather."+scalar;c.args[0]="i32 73";c.args.push_back("i32 0");
            gatherTypes.insert(scalar);edits[i]=rawRender(c,c.args,c.result,true);
        }
        for(const auto &[result,site]:raw64){
            const auto &source=site.second;
            auto c=source;c.name="@dx.op.textureGather.i32";c.type="%dx.types.ResRet.i32";
            c.args[0]="i32 73";c.args.push_back("i32 0");
            gatherTypes.insert("i32");
            const auto stem="%"+prefix+std::to_string(serial++);
            const auto high=stem+".high";
            auto text=rawRender(c,c.args,result,true);c.args.back()="i32 1";
            text+=rawRender(c,c.args,high,true);edits[site.first]=std::move(text);
            for(std::size_t i=begin+1;i<end;++i){
                if(i==site.first)continue;
                bool used=false;rawReferences(rawCode(doc.lines[i]),[&](std::string_view ref){used|=ref==result;});
                if(!used)continue;
                std::string output;unsigned lane=0;
                if(!rawExtract(doc.lines[i],source,output,lane))return false;
                const auto suffix=std::to_string(serial++);
                const auto value=stem+".value."+suffix;
                if(lane==4){
                    edits[i]="  "+output+" = extractvalue %dx.types.ResRet.i32 "+result+", 4\n";
                    continue;
                }
                std::string replacement="  "+value+".lo = extractvalue %dx.types.ResRet.i32 "+result+", "+std::to_string(lane)+"\n";
                replacement+="  "+value+".hi = extractvalue %dx.types.ResRet.i32 "+high+", "+std::to_string(lane)+"\n";
                replacement+="  "+value+".lo64 = zext i32 "+value+".lo to i64\n";
                replacement+="  "+value+".hi64 = zext i32 "+value+".hi to i64\n";
                replacement+="  "+value+".shift = shl i64 "+value+".hi64, 32\n";
                replacement+="  "+output+" = or i64 "+value+".lo64, "+value+".shift\n";
                edits[i]=std::move(replacement);
            }
        }
        begin=end;
    }
    if(edits.empty())return false;
    Fields entries,entry,properties;
    if(!doc.get("!dx.entryPoints",entries)||entries.size()!=1||!doc.get(entries[0],entry)||entry.size()!=5||
        entry[4]=="null"||!doc.get(entry[4],properties)||properties.size()%2)return false;
    bool advanced=false;
    for(const auto &line:doc.lines){
        RawCall c;std::uint32_t op=0;
        if(!rawCall(line,c)||c.args.empty()||!value32(c.args[0],op))continue;
        if(op==224||op==225){advanced=true;break;}
        unsigned offset=0;
        switch(op){
        case 60:case 61:case 62:case 63:case 64:case 65:case 254:case 255:offset=7;break;
        case 66:offset=6;break;
        default:break;
        }
        if(offset&&c.args.size()>=offset+3){
            for(unsigned j=offset;j<offset+3;++j)if(c.args[j].find('%')!=std::string::npos)advanced=true;
        }
    }
    if(!advanced){
        constexpr std::uint64_t flag=1ull<<34;
        bool found=false;
        for(std::size_t i=0;i<properties.size();i+=2){
            std::uint32_t tag=0;if(!value32(properties[i],tag))return false;
            if(tag)continue;
            std::uint64_t flags=0;if(found||!value64(properties[i+1],flags)||(flags&flag)==0)return false;
            properties[i+1]="i64 "+std::to_string(flags&~flag);found=true;
        }
        if(!found)return false;
        doc.set(entry[4],properties);
    }
    std::string types,declarations;
    for(const auto &scalar:gatherTypes){
        const auto type="%dx.types.ResRet."+scalar;
        if(original.find(type+" = type")==std::string_view::npos)
            types+=type+" = type { "+scalar+", "+scalar+", "+scalar+", "+scalar+", i32 }\n";
        const auto name="@dx.op.textureGather."+scalar;
        if(original.find(name+"(")==std::string_view::npos)
            declarations+="declare "+type+" "+name+"(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, float, i32, i32, i32) nounwind readonly\n";
    }
    bool typesWritten=false,declsWritten=false;
    for(std::size_t i=0;i<doc.lines.size();++i){
        const auto code=rawCode(doc.lines[i]);
        if(!typesWritten&&(begins(code,"define ")||begins(code,"declare ")||begins(code,"@"))){variant+=types;typesWritten=true;}
        if(!declsWritten&&(begins(code,"attributes ")||begins(code,"!"))){variant+=declarations;declsWritten=true;}
        if(begins(code,"declare ")&&std::any_of(rawDeclarations.begin(),rawDeclarations.end(),[&](const auto &name){return code.find(name+"(")!=std::string_view::npos;}))continue;
        const auto edit=edits.find(i);
        if(edit!=edits.end())variant+=edit->second;else variant+=doc.lines[i]+"\n";
    }
    return typesWritten&&declsWritten;
}

bool scalarizeRawBufferModule(std::string_view original,std::string &variant)
{
    variant.clear();
    if(original.find("@dx.op.bufferStore.")==std::string_view::npos&&
       original.find("@dx.op.bufferLoad.")==std::string_view::npos&&
       original.find("@dx.op.rawBufferStore.")==std::string_view::npos&&
       original.find("@dx.op.rawBufferLoad.")==std::string_view::npos)return false;
    ModuleText doc(original);
    const auto ranges=bufferRanges(doc);
    std::string prefix="asb.raw.lane.";
    while(original.find(prefix)!=std::string_view::npos)prefix+="x";
    std::size_t serial=0;bool changed=false;
    std::map<std::size_t,std::string> edits;
    for(std::size_t begin=0;begin<doc.lines.size();++begin){
        if(!begins(trim(doc.lines[begin]),"define "))continue;
        std::size_t end=begin+1;
        while(end<doc.lines.size()&&trim(doc.lines[end])!="}")++end;
        if(end==doc.lines.size())return false;
        std::map<std::string,BufferAddressKind,std::less<>> handles;
        for(std::size_t i=begin+1;i<end;++i){
            RawCall c;BufferAddressKind kind;
            if(rawCall(doc.lines[i],c)&&bufferHandleDeclaration(c,ranges,kind))handles.emplace(c.result,kind);
        }
        // Index references once per actual function. Large shaders can
        // contain thousands of raw loads; avoid a full IR scan per load.
        std::map<std::string,std::vector<std::size_t>,std::less<>> loadUses;
        for(std::size_t i=begin+1;i<end;++i){
            RawCall c;RawOperation op;
            if(rawCall(doc.lines[i],c)&&describeRawOperation(c,handles,op)&&!op.store)
                loadUses.emplace(c.result,std::vector<std::size_t>{});
        }
        for(std::size_t i=begin+1;i<end;++i)
            rawReferences(doc.lines[i],[&](std::string_view token){
                const auto found=loadUses.find(token);if(found==loadUses.end())return;
                auto &uses=found->second;
                if(uses.empty()||uses.back()!=i)uses.push_back(i);
            });
        for(std::size_t i=begin+1;i<end;++i){
            RawCall c;RawOperation op;
            if(!rawCall(doc.lines[i],c)||!describeRawOperation(c,handles,op))continue;
            if(op.store){
                if(op.mask==1)continue;
                std::string replacement=rawRender(c,rawScalarArgs(c,op,0,
                    trim(std::string_view(c.args[op.addressArgument]).substr(4))),{},true);
                for(unsigned lane=1;lane<4;++lane)if(op.mask&(1u<<lane)){
                    std::string unused;rawEmitLane(c,op,lane,prefix+std::to_string(serial++),replacement,unused);
                }
                edits[i]=std::move(replacement);changed=true;continue;
            }
            struct Use{std::size_t line;unsigned lane;std::string result;};
            std::vector<Use> uses;unsigned usedMask=0;bool opaque=false;
            const auto foundUses=loadUses.find(c.result);
            if(foundUses==loadUses.end())continue;
            for(const auto j:foundUses->second){
                if(j==i)continue;
                Use use{j,0,{}};
                // The fifth component is the native sparse-feedback
                // status. Do not synthesize or reinterpret it; preserve
                // that complete original operation until a real per-lane
                // feedback implementation is available.
                if(!rawExtract(doc.lines[j],c,use.result,use.lane)||use.lane==4||
                    !(op.mask&(1u<<use.lane))){opaque=true;break;}
                usedMask|=1u<<use.lane;uses.push_back(std::move(use));
            }
            if(opaque||uses.empty()||(!(usedMask&~1u)&&(!op.extended||op.mask==1)))continue;
            // Keep the original numeric result definition for lane zero.
            // Named extra scalar values do not perturb LLVM's numbered
            // SSA or implicit basic-block sequence.
            std::string replacement=rawRender(c,rawScalarArgs(c,op,0,
                trim(std::string_view(c.args[op.addressArgument]).substr(4))),c.result,true);
            std::array<std::string,4> values{};
            for(unsigned lane=1;lane<4;++lane)if(usedMask&(1u<<lane))
                rawEmitLane(c,op,lane,prefix+std::to_string(serial++),replacement,values[lane]);
            for(const auto &use:uses)if(use.lane){
                const auto &v=values[use.lane];
                // A select of the same value is an exact SSA copy;
                // preserve the original result number and all users.
                edits[use.line]="  "+use.result+" = select i1 true, "+op.scalar+" "+v+", "+op.scalar+" "+v+"\n";
            }
            edits[i]=std::move(replacement);changed=true;
        }
        begin=end;
    }
    if(!changed)return false;
    if(original.find("!\"dxbc2dxil ")!=std::string_view::npos&&!normalizeLegacyModule(doc))return false;
    for(std::size_t i=0;i<doc.lines.size();++i){
        const auto it=edits.find(i);
        if(it!=edits.end())variant+=it->second;
        else{variant+=doc.lines[i];variant+='\n';}
    }
    return true;
}

bool composeGeometryProjectionModule(std::string_view application,std::string_view projection,std::string &variant)
{
    variant.clear();
    if(application.find("%asb.gs.")!=std::string_view::npos||application.find("@asb.gs.")!=std::string_view::npos)return false;
    ModuleText app(application),helper(projection);
    struct Stage {
        Fields entry,signature,properties,state,model,resources={"null","null","null","null"};
        std::string entryNode,stateNode,resourceNode,symbol;
    };
    auto readStage=[](const ModuleText &doc,Stage &stage){
        Fields refs;
        if(!doc.get("!dx.shaderModel",refs)||refs.size()!=1||!doc.get(refs[0],stage.model)||
            stage.model.size()!=3||stage.model[0]!="!\"gs\""||
            !doc.get("!dx.entryPoints",refs)||refs.size()!=1)return false;
        stage.entryNode=refs[0];
        if(!doc.get(stage.entryNode,stage.entry)||stage.entry.size()!=5||
            !doc.get(stage.entry[2],stage.signature)||stage.signature.size()!=3||
            !doc.get(stage.entry[4],stage.properties)||stage.properties.size()%2)return false;
        const auto symbol=stage.entry[0].find('@');if(symbol==std::string::npos)return false;
        stage.symbol=stage.entry[0].substr(symbol);
        for(std::size_t i=0;i<stage.properties.size();i+=2){
            std::uint32_t tag=0;if(!value32(stage.properties[i],tag))return false;
            if(tag==1)stage.stateNode=stage.properties[i+1];
        }
        if(stage.stateNode.empty()||!doc.get(stage.stateNode,stage.state)||stage.state.size()!=5)return false;
        if(doc.has("!dx.resources")){
            if(!doc.get("!dx.resources",refs)||refs.size()!=1||refs[0]!=stage.entry[3]||
                !doc.get(refs[0],stage.resources)||stage.resources.size()!=4)return false;
            stage.resourceNode=refs[0];
        }else if(stage.entry[3]!="null")return false;
        return true;
    };
    Stage source,generated;
    if(!readStage(app,source)||!readStage(helper,generated)||source.model!=generated.model)return false;
    std::uint32_t sourceMax=0,sourceStreams=0,sourceTopology=0,instances=0,projectedMax=0,projectedStreams=0,projectedTopology=0;
    if(!value32(source.state[1],sourceMax)||!sourceMax||!value32(source.state[2],sourceStreams)||!(sourceStreams&1)||
        !value32(source.state[3],sourceTopology)||!value32(source.state[4],instances)||!instances||
        !value32(generated.state[1],projectedMax)||!projectedMax||!value32(generated.state[2],projectedStreams)||projectedStreams!=1||
        !value32(generated.state[3],projectedTopology)||projectedTopology!=5)return false;
    const auto vertices=sourceTopology==1?1u:sourceTopology==3?2u:sourceTopology==5?3u:0u;
    if(!vertices)return false;
    const auto primitiveCapacity=sourceMax>=vertices?std::uint64_t(sourceMax-vertices+1):0ull;
    const auto outputCapacity=std::max<std::uint64_t>(1,primitiveCapacity*projectedMax);
    if(outputCapacity*instances>1024)return false;

    struct Element {
        std::uint32_t id=0,rows=0,cols=0,reg=0,column=0,component=0,stream=0,offset=0;
        std::string name;
        std::vector<std::uint32_t> indices;
    };
    auto readElements=[](const ModuleText &doc,const std::string &reference,std::map<std::uint32_t,Element> &elements){
        Fields refs;
        if(reference=="null"||!doc.get(reference,refs))return false;
        for(const auto &ref:refs){
            Element e;Fields row,indices;
            if(!doc.get(ref,row)||row.size()!=11||!value32(row[0],e.id)||
                !value8(row[2],e.component)||!doc.get(row[4],indices)||!value32(row[6],e.rows)||!e.rows||
                !value8(row[7],e.cols)||!e.cols||e.cols>4||!value32(row[8],e.reg)||
                !value8(row[9],e.column)||indices.size()!=e.rows||
                !begins(row[1],"!\"")||row[1].size()<3||row[1].back()!='"')return false;
            e.name=row[1].substr(2,row[1].size()-3);
            for(const auto &index:indices){std::uint32_t v=0;if(!value32(index,v))return false;e.indices.push_back(v);}
            if(row[10]!="null"){
                Fields extensions;if(!doc.get(row[10],extensions)||extensions.size()%2)return false;
                for(std::size_t i=0;i<extensions.size();i+=2){
                    std::uint32_t tag=0;if(!value32(extensions[i],tag))return false;
                    if(tag==0&&!value32(extensions[i+1],e.stream))return false;
                }
            }
            if(!elements.emplace(e.id,std::move(e)).second)return false;
        }
        return true;
    };
    std::map<std::uint32_t,Element> outputs,inputs;
    if(!readElements(app,source.signature[1],outputs)||!readElements(helper,generated.signature[0],inputs))return false;
    struct CaptureRow {std::uint32_t reg,column,offset,cols,component;};
    std::vector<CaptureRow> rows;
    std::uint32_t scalars=0;
    for(auto &[id,e]:outputs){
        if(e.stream)continue;
        if(e.reg>=32||e.rows>32-e.reg||e.column>4-e.cols||e.rows*e.cols>128-scalars||
            (e.component!=2&&e.component!=3&&e.component!=4&&e.component!=5&&e.component!=8&&e.component!=9))return false;
        e.offset=scalars;
        for(unsigned row=0;row<e.rows;++row)rows.push_back({e.reg+row,e.column,e.offset+row*e.cols,e.cols,e.component});
        scalars+=e.rows*e.cols;
    }
    if(!scalars)return false;
    const auto pendingType="["+std::to_string(scalars)+" x i32]",ringType="["+std::to_string(scalars*vertices)+" x i32]";
    std::sort(rows.begin(),rows.end(),[](const auto &a,const auto &b){return std::tie(a.reg,a.column)<std::tie(b.reg,b.column);});
    for(const auto &[id,e]:inputs){
        if(e.name!="ASB_GS_CAPTURE"||e.stream)return false;
        for(auto index:e.indices)if(index>=rows.size()||rows[index].cols!=e.cols)return false;
    }

    std::map<std::string,std::string,std::less<>> typeNames,appTypes;
    std::set<std::string> declarations;
    std::size_t firstAppFunction=app.lines.size(),appEntryStart=app.lines.size(),appEntryEnd=app.lines.size(),firstAppAttribute=app.lines.size();
    std::uint32_t nextAttribute=0;
    auto symbol=[](std::string_view text){
        const auto start=text.find('@'),end=text.find('(',start);
        return start==std::string_view::npos||end==std::string_view::npos?std::string{}:std::string(text.substr(start,end-start));
    };
    for(std::size_t i=0;i<app.lines.size();++i){
        const auto line=trim(app.lines[i]);const auto type=line.find(" = type ");
        if(type!=std::string_view::npos&&begins(line,"%"))appTypes.emplace(std::string(line.substr(0,type)),std::string(line));
        if(begins(line,"define ")||begins(line,"declare ")){
            firstAppFunction=std::min(firstAppFunction,i);
            if(begins(line,"declare "))declarations.insert(symbol(line));
            else if(symbol(line)==source.symbol)appEntryStart=i;
        }
        if(appEntryStart!=app.lines.size()&&appEntryEnd==app.lines.size()&&line=="}")appEntryEnd=i;
        if(begins(line,"attributes #")){
            firstAppAttribute=std::min(firstAppAttribute,i);
            const auto end=line.find(' ',12);std::uint32_t n=0;
            if(end==std::string_view::npos||!number(line.substr(12,end-12),n)||n==UINT32_MAX)return false;
            nextAttribute=std::max(nextAttribute,n+1);
        }else if(begins(line,"!"))firstAppAttribute=std::min(firstAppAttribute,i);
    }
    if(appEntryStart>=appEntryEnd||firstAppFunction>=firstAppAttribute)return false;
    for(const auto &line:helper.lines){
        const auto text=trim(line);const auto at=text.find(" = type ");
        if(begins(text,"@")){
            const auto end=text.find(" = ");if(end==std::string_view::npos)return false;
            const std::string name(text.substr(0,end));
            if(!typeNames.emplace(name,"@asb.gs.global."+std::to_string(typeNames.size())).second)return false;
            continue;
        }
        if(at==std::string_view::npos||!begins(text,"%"))continue;
        const std::string name(text.substr(0,at));
        if(auto found=appTypes.find(name);found!=appTypes.end()&&found->second!=text){
            if(begins(name,"%dx.types."))return false;
            const auto renamed="%asb.gs.type."+std::to_string(typeNames.size());
            if(appTypes.count(renamed))return false;
            typeNames.emplace(name,renamed);
        }
    }
    auto replaceTypes=[&](std::string_view text){
        std::string result;
        for(std::size_t at=0;at<text.size();){
            if(text[at]=='%'||text[at]=='@'){
                std::size_t end=at+1;while(end<text.size()&&rawIdentifierChar(text[end]))++end;
                const auto key=text.substr(at,end-at);
                const auto found=typeNames.find(key);
                if(found!=typeNames.end())result+=found->second;else result.append(key);
                at=end;
            }else result+=text[at++];
        }
        return result;
    };
    auto remapAttributes=[&](std::string_view text){
        std::string result;
        for(std::size_t at=0;at<text.size();){
            if(text[at]=='#'&&at+1<text.size()&&text[at+1]>='0'&&text[at+1]<='9'){
                auto end=at+1;while(end<text.size()&&text[end]>='0'&&text[end]<='9')++end;
                std::uint32_t n=0;if(!number(text.substr(at+1,end-at-1),n)||n>UINT32_MAX-nextAttribute)return std::string{};
                result+="#"+std::to_string(n+nextAttribute);at=end;
            }else result+=text[at++];
        }
        return result;
    };
    std::map<std::string,std::string,std::less<>> imported;
    std::function<std::string(const std::string &)> clone=[&](const std::string &field)->std::string{
        std::uint32_t id=0;
        if(field.size()<2||field.front()!='!'||!number(std::string_view(field).substr(1),id))return replaceTypes(field);
        if(const auto at=imported.find(field);at!=imported.end())return at->second;
        const auto location=helper.metadata.find(field);
        if(location==helper.metadata.end()||app.next==UINT32_MAX)return {};
        const auto &line=helper.lines[location->second];
        const auto split=line.find(" = ");if(split==std::string::npos)return {};
        auto value=trim(std::string_view(line).substr(split+3));
        const bool distinct=begins(value,"distinct ");
        if(distinct)value.remove_prefix(sizeof("distinct ")-1);
        Fields node;if(!tuple(value,node))return {};
        const auto target=app.add({});imported.emplace(field,target);
        for(auto &operand:node){operand=clone(operand);if(operand.empty())return {};}
        app.set(target,node);
        if(distinct)app.lines[app.metadata.at(target)]=target+" = distinct "+renderTuple(node);
        return target;
    };
    auto remapMetadata=[&](std::string_view text,std::string &result){
        result.clear();bool quoted=false,escaped=false;
        for(std::size_t at=0;at<text.size();){
            const auto c=text[at];
            if(quoted){
                result+=c;++at;
                if(escaped)escaped=false;else if(c=='\\')escaped=true;else if(c=='"')quoted=false;
                continue;
            }
            if(c=='"'){quoted=true;result+=c;++at;continue;}
            if(c==';'){result.append(text.substr(at));break;}
            if(c=='!'&&at+1<text.size()&&text[at+1]>='0'&&text[at+1]<='9'){
                auto end=at+1;while(end<text.size()&&text[end]>='0'&&text[end]<='9')++end;
                const auto reference=clone(std::string(text.substr(at,end-at)));
                if(reference.empty())return false;
                result+=reference;at=end;
            }else result+=text[at++];
        }
        return !quoted;
    };
    auto generatedOutputs=clone(generated.signature[1]);
    if(generatedOutputs.empty())return false;
    source.signature[1]=std::move(generatedOutputs);
    app.set(source.entry[2],source.signature);
    source.state[1]="i32 "+std::to_string(outputCapacity);
    source.state[2]="i32 1";source.state[3]=generated.state[3];
    app.set(source.stateNode,source.state);
    auto flags=[](const Fields &props,std::uint64_t &bits){
        bits=0;
        for(std::size_t i=0;i<props.size();i+=2)if(props[i]=="i32 0")return value64(props[i+1],bits);
        return true;
    };
    std::uint64_t originalFlags=0,helperFlags=0;
    if(!flags(source.properties,originalFlags)||!flags(generated.properties,helperFlags))return false;
    bool foundFlags=false;
    for(std::size_t i=0;i<source.properties.size();i+=2)if(source.properties[i]=="i32 0"){
        source.properties[i+1]="i64 "+std::to_string(originalFlags|helperFlags);foundFlags=true;break;
    }
    if(!foundFlags)source.properties.insert(source.properties.begin(),{"i32 0","i64 "+std::to_string(helperFlags)});
    app.set(source.entry[4],source.properties);
    std::uint32_t cbvId=0,helperCbvId=UINT32_MAX;
    for(unsigned resourceClass=0;resourceClass<4;++resourceClass)if(generated.resources[resourceClass]!="null"){
        if(resourceClass!=2)return false;
        Fields current,added;
        if(source.resources[2]!="null"&&!app.get(source.resources[2],current))return false;
        if(!helper.get(generated.resources[2],added)||added.size()!=1)return false;
        for(const auto &ref:current){
            Fields row;std::uint32_t id=0,space=0;
            if(!app.get(ref,row)||row.size()!=8||!value32(row[0],id)||id==UINT32_MAX||
                !value32(row[3],space)||space==lineRasterSpace)return false;
            cbvId=std::max(cbvId,id+1);
        }
        Fields row;std::uint32_t space=0,reg=0;
        if(!helper.get(added[0],row)||row.size()!=8||!value32(row[0],helperCbvId)||
            !value32(row[3],space)||space!=lineRasterSpace||!value32(row[4],reg)||reg)return false;
        const auto ref=clone(added[0]);if(ref.empty()||!app.get(ref,row))return false;
        row[0]="i32 "+std::to_string(cbvId);app.set(ref,row);current.push_back(ref);
        if(source.resources[2]=="null")source.resources[2]=app.add(current);else app.set(source.resources[2],current);
        if(source.resourceNode.empty()){source.resourceNode=app.add(source.resources);app.set("!dx.resources",{source.resourceNode});}
        else app.set(source.resourceNode,source.resources);
        source.entry[3]=source.resourceNode;
    }
    app.set(source.entryNode,source.entry);
    if(helper.has("!dx.typeAnnotations")){
        Fields refs,appRefs,structs={"i32 0"};std::string appStructNode;
        if(!helper.get("!dx.typeAnnotations",refs))return false;
        if(app.has("!dx.typeAnnotations")&&!app.get("!dx.typeAnnotations",appRefs))return false;
        for(const auto &ref:appRefs){
            Fields row;if(!app.get(ref,row)||row.empty())return false;
            if(row[0]=="i32 0"){appStructNode=ref;structs=row;break;}
        }
        for(const auto &ref:refs){
            Fields row;if(!helper.get(ref,row)||row.empty())return false;
            if(row[0]!="i32 0")continue;
            if(row.size()%2!=1)return false;
            for(std::size_t i=1;i<row.size();i+=2){
                const auto type=replaceTypes(row[i]);
                if(std::find(structs.begin(),structs.end(),type)!=structs.end())continue;
                const auto annotation=clone(row[i+1]);if(annotation.empty())return false;
                structs.push_back(type);structs.push_back(annotation);
            }
        }
        if(structs.size()>1){
            if(appStructNode.empty()){appStructNode=app.add(structs);appRefs.insert(appRefs.begin(),appStructNode);}
            else app.set(appStructNode,structs);
            app.set("!dx.typeAnnotations",appRefs);
        }
    }

    struct Scratch {std::string type;std::size_t index;};
    std::map<std::string,Scratch,std::less<>> scratch;
    std::string scratchParameters,scratchAllocations,scratchStorageArguments;
    bool scratchEntry=false;
    for(const auto &line:helper.lines){
        const auto text=trim(line);
        if(begins(text,"define ")){
            scratchEntry=symbol(text)==generated.symbol;continue;
        }
        if(text=="}"){scratchEntry=false;continue;}
        if(!scratchEntry)continue;
        const auto at=text.find(" = alloca ");
        if(at==std::string_view::npos)continue;
        const auto name=text.substr(0,at);
        const auto allocation=text.substr(at+sizeof(" = alloca ")-1);
        const auto align=allocation.find(", align ");
        if(!begins(name,"%")||align==std::string_view::npos)return false;
        const auto type=allocation.substr(0,align);
        std::uint32_t alignment=0;
        if(type.empty()||type.find(',')!=std::string_view::npos||
            !number(allocation.substr(align+sizeof(", align ")-1),alignment)||!alignment)return false;
        const auto index=scratch.size();
        const auto parameter="%asb.gs.scratch."+std::to_string(index);
        const auto storage="%asb.gs.scratch.storage."+std::to_string(index);
        const auto renamedType=replaceTypes(type);
        const auto renamedAllocation=replaceTypes(allocation);
        if(!scratch.emplace(std::string(name),Scratch{renamedType,index}).second)return false;
        scratchParameters+=", "+renamedType+"* "+parameter;
        scratchStorageArguments+=", "+renamedType+"* "+storage;
        scratchAllocations+="  "+storage+" = alloca "+renamedAllocation+"\n";
    }

    std::string helperTypes,helperDeclarations,helperAttributes,projector;
    bool inHelper=false,seenHelper=false;
    std::uint32_t serial=0;
    auto temporary=[&](){return "%asb.gs."+std::to_string(serial++);};
    for(const auto &text:helper.lines){
        const auto line=trim(text);const auto at=line.find(" = type ");
        if(!inHelper&&at!=std::string_view::npos&&begins(line,"%")){
            const auto name=std::string(line.substr(0,at));
            if(!appTypes.count(name)||typeNames.count(name))helperTypes+=replaceTypes(line)+"\n";
            continue;
        }
        if(begins(line,"define ")){
            if(symbol(line)!=generated.symbol||seenHelper)return false;
            projector+="define internal void @asb.gs.project("+ringType+"* %asb.gs.ring, i32 %asb.gs.v0, i32 %asb.gs.v1, i32 %asb.gs.v2"+scratchParameters+") alwaysinline {\n";
            inHelper=true;seenHelper=true;continue;
        }
        if(inHelper&&line=="}"){projector+="}\n";inHelper=false;continue;}
        if(!inHelper){
            if(begins(line,"declare ")){
                const auto name=symbol(line);
                if(name.empty())return false;
                if(declarations.insert(name).second)helperDeclarations+=remapAttributes(replaceTypes(line))+"\n";
            }else if(begins(line,"attributes #"))helperAttributes+=remapAttributes(line)+"\n";
            else if(begins(line,"@"))helperTypes+=replaceTypes(line)+"\n";
            continue;
        }
        const auto allocation=line.find(" = alloca ");
        if(allocation!=std::string_view::npos){
            const auto name=line.substr(0,allocation);
            const auto found=scratch.find(name);if(found==scratch.end())return false;
            const auto &value=found->second;
            projector+="  "+std::string(name)+" = getelementptr inbounds "+value.type+", "+value.type+
                "* %asb.gs.scratch."+std::to_string(value.index)+", i32 0\n";
            continue;
        }
        RawCall call;std::uint32_t opcode=0;
        if(rawCall(line,call)&&!call.args.empty()&&value32(call.args[0],opcode)&&opcode==4&&begins(call.name,"@dx.op.loadInput.")){
            std::uint32_t id=0,row=0,column=0;
            if(call.args.size()!=5||!value32(call.args[1],id)||!value32(call.args[2],row)||!value8(call.args[3],column)||
                !begins(call.args[4],"i32 ")||call.result.empty())return false;
            const auto input=inputs.find(id);
            if(input==inputs.end()||row>=input->second.rows||column>=input->second.cols)return false;
            const auto &field=rows[input->second.indices[row]];
            std::string vertex;
            std::uint32_t index=0;
            if(value32(call.args[4],index)){
                if(index>=vertices)return false;
                vertex="%asb.gs.v"+std::to_string(index);
            }else{
                const auto axis=call.args[4].substr(4);
                const auto zero=temporary();projector+="  "+zero+" = icmp eq i32 "+axis+", 0\n";
                vertex=temporary();
                std::string other="%asb.gs.v1";
                if(vertices==3){
                    const auto one=temporary(),alternative=temporary();
                    projector+="  "+one+" = icmp eq i32 "+axis+", 1\n  "+alternative+" = select i1 "+one+
                        ", i32 %asb.gs.v1, i32 %asb.gs.v2\n";other=alternative;
                }
                projector+="  "+vertex+" = select i1 "+zero+", i32 %asb.gs.v0, i32 "+other+"\n";
            }
            const auto offset=temporary(),address=temporary(),ptr=temporary(),bits=temporary();
            projector+="  "+offset+" = mul i32 "+vertex+", "+std::to_string(scalars)+"\n  "+address+" = add i32 "+offset+
                ", "+std::to_string(field.offset+column)+"\n  "+ptr+" = getelementptr inbounds "+ringType+", "+ringType+"* %asb.gs.ring, i32 0, i32 "+
                address+"\n  "+bits+" = load i32, i32* "+ptr+", align 4\n";
            if(call.type=="float")projector+="  "+call.result+" = bitcast i32 "+bits+" to float\n";
            else if(call.type=="i32")projector+="  "+call.result+" = add i32 "+bits+", 0\n";
            else if(call.type=="half"){
                const auto value=temporary();projector+="  "+value+" = bitcast i32 "+bits+" to float\n  "+call.result+" = fptrunc float "+value+" to half\n";
            }else if(call.type=="i16")projector+="  "+call.result+" = trunc i32 "+bits+" to i16\n";
            else return false;
            continue;
        }
        if(rawCall(line,call)&&call.name=="@dx.op.createHandle"){
            std::uint32_t type=0,id=0;
            if(call.args.size()!=5||!value8(call.args[1],type)||type!=2||!value32(call.args[2],id)||id!=helperCbvId)return false;
            call.args[2]="i32 "+std::to_string(cbvId);
            std::string remapped;
            if(!remapMetadata(remapAttributes(replaceTypes(rawRender(call,call.args,call.result,true))),remapped))return false;
            projector+=remapped;continue;
        }
        if(line.find("@dx.op.primitiveID")!=std::string_view::npos)return false;
        std::string remapped;
        if(!remapMetadata(remapAttributes(replaceTypes(text)),remapped))return false;
        projector+=remapped+"\n";
    }
    if(!seenHelper||inHelper)return false;
    std::string emitter="define internal void @asb.gs.emit("+pendingType+"* %asb.gs.pending, "+ringType+"* %asb.gs.ring, i32* %asb.gs.count"+scratchParameters+") alwaysinline {\n"
        "  %asb.gs.old = load i32, i32* %asb.gs.count, align 4\n"
        "  %asb.gs.slot = urem i32 %asb.gs.old, "+std::to_string(vertices)+"\n"
        "  %asb.gs.base = mul i32 %asb.gs.slot, "+std::to_string(scalars)+"\n";
    for(unsigned i=0;i<scalars;++i){
        const auto from=temporary(),value=temporary(),offset=temporary(),to=temporary();
        emitter+="  "+from+" = getelementptr inbounds "+pendingType+", "+pendingType+"* %asb.gs.pending, i32 0, i32 "+std::to_string(i)+"\n  "+value+
            " = load i32, i32* "+from+", align 4\n  "+offset+" = add i32 %asb.gs.base, "+std::to_string(i)+
            "\n  "+to+" = getelementptr inbounds "+ringType+", "+ringType+"* %asb.gs.ring, i32 0, i32 "+offset+"\n  store i32 "+value+", i32* "+to+", align 4\n";
    }
    emitter+="  %asb.gs.next = add i32 %asb.gs.old, 1\n  store i32 %asb.gs.next, i32* %asb.gs.count, align 4\n"
        "  %asb.gs.ready = icmp uge i32 %asb.gs.next, "+std::to_string(vertices)+
        "\n  br i1 %asb.gs.ready, label %asb.gs.complete, label %asb.gs.done\nasb.gs.complete:\n";
    if(vertices==3){
        emitter+="  %asb.gs.first = sub i32 %asb.gs.old, 2\n  %asb.gs.first.slot = urem i32 %asb.gs.first, 3\n"
            "  %asb.gs.second = sub i32 %asb.gs.old, 1\n  %asb.gs.second.slot = urem i32 %asb.gs.second, 3\n"
            "  %asb.gs.parity = and i32 %asb.gs.first, 1\n  %asb.gs.odd = icmp ne i32 %asb.gs.parity, 0\n"
            "  %asb.gs.middle = select i1 %asb.gs.odd, i32 %asb.gs.slot, i32 %asb.gs.second.slot\n"
            "  %asb.gs.last = select i1 %asb.gs.odd, i32 %asb.gs.second.slot, i32 %asb.gs.slot\n"
            "  call void @asb.gs.project("+ringType+"* %asb.gs.ring, i32 %asb.gs.first.slot, i32 %asb.gs.middle, i32 %asb.gs.last"+scratchParameters+")\n";
    }else if(vertices==2){
        emitter+="  %asb.gs.first = sub i32 %asb.gs.old, 1\n  %asb.gs.first.slot = urem i32 %asb.gs.first, 2\n"
            "  call void @asb.gs.project("+ringType+"* %asb.gs.ring, i32 %asb.gs.first.slot, i32 %asb.gs.slot, i32 0"+scratchParameters+")\n";
    }else emitter+="  call void @asb.gs.project("+ringType+"* %asb.gs.ring, i32 0, i32 0, i32 0"+scratchParameters+")\n";
    emitter+="  br label %asb.gs.done\nasb.gs.done:\n  ret void\n}\n";
    std::string prolog=scratchAllocations+"  %asb.gs.pending.storage = alloca "+pendingType+", align 4\n  %asb.gs.ring.storage = alloca "+ringType+
        ", align 4\n  %asb.gs.count.storage = alloca i32, align 4\n  store i32 0, i32* %asb.gs.count.storage, align 4\n";
    for(unsigned i=0;i<scalars;++i){
        const auto ptr=temporary();prolog+="  "+ptr+" = getelementptr inbounds "+pendingType+", "+pendingType+"* %asb.gs.pending.storage, i32 0, i32 "+std::to_string(i)+
            "\n  store i32 0, i32* "+ptr+", align 4\n";
    }
    std::size_t insertion=appEntryStart+1;
    while(insertion<appEntryEnd){const auto line=trim(app.lines[insertion]);if(line.empty()||line.front()==';'||line.back()==':'||
        line.find(" = alloca ")!=std::string_view::npos)++insertion;else break;}
    for(std::size_t i=0;i<app.lines.size();++i){
        if(i==firstAppFunction)variant+=helperTypes;
        if(i==insertion)variant+=prolog;
        if(i==firstAppAttribute)variant+=projector+emitter+helperDeclarations+helperAttributes;
        const auto line=trim(app.lines[i]);
        if(begins(line,"!dx.rootSignature = ")||begins(line,"!dx.viewIdState = "))continue;
        RawCall call;
        if((i<=appEntryStart||i>=appEntryEnd)&&rawCall(line,call)&&
            (begins(call.name,"@dx.op.storeOutput.")||call.name=="@dx.op.emitStream"||
             call.name=="@dx.op.cutStream"||call.name=="@dx.op.emitThenCutStream"))return false;
        if(i>appEntryStart&&i<appEntryEnd&&rawCall(line,call)){
            std::uint32_t opcode=0;
            if(!call.args.empty()&&value32(call.args[0],opcode)&&opcode==5&&begins(call.name,"@dx.op.storeOutput.")){
                std::uint32_t id=0,column=0;
                if(call.args.size()!=5||!value32(call.args[1],id)||!begins(call.args[2],"i32 ")||!value8(call.args[3],column))return false;
                const auto at=outputs.find(id);if(at==outputs.end()||column>=at->second.cols)return false;
                const auto &e=at->second;if(e.stream)continue;
                std::string bits;
                const auto value=call.args[4];
                if(begins(value,"i32 "))bits=value.substr(4);
                else if(begins(value,"float ")){bits=temporary();variant+="  "+bits+" = bitcast "+value+" to i32\n";}
                else if(begins(value,"half ")){
                    const auto widened=temporary();bits=temporary();
                    variant+="  "+widened+" = fpext "+value+" to float\n  "+bits+" = bitcast float "+widened+" to i32\n";
                }else if(begins(value,"i16 ")){bits=temporary();variant+="  "+bits+" = "+std::string(e.component==2?"sext ":"zext ")+value+" to i32\n";}
                else return false;
                std::uint32_t row=0;std::string offset;
                if(value32(call.args[2],row)){
                    if(row>=e.rows)return false;
                    offset=std::to_string(e.offset+row*e.cols+column);
                }else{
                    const auto bounded=temporary(),scaled=temporary();offset=temporary();
                    variant+="  "+bounded+" = urem "+call.args[2]+", "+std::to_string(e.rows)+"\n  "+scaled+
                        " = mul i32 "+bounded+", "+std::to_string(e.cols)+"\n  "+offset+" = add i32 "+scaled+", "+std::to_string(e.offset+column)+"\n";
                }
                const auto ptr=temporary();variant+="  "+ptr+" = getelementptr inbounds "+pendingType+", "+pendingType+"* %asb.gs.pending.storage, i32 0, i32 "+offset+
                    "\n  store i32 "+bits+", i32* "+ptr+", align 4\n";continue;
            }
            if(call.name=="@dx.op.emitStream"||call.name=="@dx.op.cutStream"||call.name=="@dx.op.emitThenCutStream"){
                std::uint32_t stream=0;
                if(call.args.size()!=2||!value8(call.args[1],stream)||stream>3||!(sourceStreams&(1u<<stream)))return false;
                if(!stream){
                    if(call.name!="@dx.op.cutStream")variant+="  call void @asb.gs.emit("+pendingType+"* %asb.gs.pending.storage, "+ringType+"* %asb.gs.ring.storage, i32* %asb.gs.count.storage"+scratchStorageArguments+")\n";
                    if(call.name!="@dx.op.emitStream")variant+="  store i32 0, i32* %asb.gs.count.storage, align 4\n";
                }
                continue;
            }
        }
        variant+=app.lines[i]+"\n";
    }
    if(application.find("!\"dxbc2dxil ")!=std::string_view::npos){
        ModuleText normalized(variant);
        if(!normalizeLegacyModule(normalized))return false;
        variant.clear();for(const auto &line:normalized.lines)variant+=line+"\n";
    }
    return true;
}

} // namespace asb::ddi
