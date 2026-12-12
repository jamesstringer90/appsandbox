#pragma once

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace asb::dxil {

using Fields=std::vector<std::string>;
inline std::string_view trim(std::string_view s)
{
    while(!s.empty()&&(s.front()==' '||s.front()=='\t'||s.front()=='\r'))s.remove_prefix(1);
    while(!s.empty()&&(s.back()==' '||s.back()=='\t'||s.back()=='\r'))s.remove_suffix(1);
    return s;
}
inline bool begins(std::string_view v,std::string_view prefix)
{return v.size()>=prefix.size()&&v.substr(0,prefix.size())==prefix;}
inline bool number(std::string_view s,std::uint32_t &result)
{
    s=trim(s);const auto parsed=std::from_chars(s.data(),s.data()+s.size(),result);
    return parsed.ec==std::errc()&&parsed.ptr==s.data()+s.size();
}
inline bool value64(std::string_view s,std::uint64_t &result)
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
inline bool value32(std::string_view s,std::uint32_t &result)
{
    s=trim(s);if(!begins(s,"i32 "))return false;s=trim(s.substr(4));
    if(!s.empty()&&s.front()=='-'){
        std::int32_t signedValue=0;const auto parsed=std::from_chars(s.data(),s.data()+s.size(),signedValue);
        if(parsed.ec!=std::errc()||parsed.ptr!=s.data()+s.size())return false;
        result=static_cast<std::uint32_t>(signedValue);return true;
    }
    return number(s,result);
}
inline bool value8(std::string_view s,std::uint32_t &result)
{
    s=trim(s);return begins(s,"i8 ")&&number(s.substr(3),result)&&result<=255;
}
inline bool tuple(std::string_view text,Fields &fields)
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
inline std::string renderTuple(const Fields &fields)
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

struct RawCall {
    std::string result, type, name, suffix;
    Fields args;
};

inline std::string_view rawCode(std::string_view line)
{
    const auto comment=line.find(';');
    return trim(line.substr(0,comment));
}
inline bool rawCall(std::string_view text,RawCall &out,bool library=false)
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
inline constexpr std::string_view preserveFloatDenorms="\"fp32-denorm-mode\"=\"preserve\"";

inline bool rewriteLegacyHalf(std::string_view original,std::string &variant,
    bool (*normalizeLegacyModule)(ModuleText &)=nullptr)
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
        const auto subnormalValue=emit("small","select i1 "+tiny+", i32 0, i32 "+subnormal);
        const auto normalBits=emit("normalBits","lshr i32 "+magnitude+", 13");
        const auto normal=emit("normal","sub i32 "+normalBits+", 114688");
        const auto belowNormal=emit("belowNormal","icmp ult i32 "+exponent+", 113");
        const auto finite=emit("finite","select i1 "+belowNormal+", i32 "+subnormalValue+", i32 "+normal);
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
    if(normalizeLegacyModule&&original.find("!\"dxbc2dxil ")!=std::string_view::npos&&
        original.find("!dx.resources")!=std::string_view::npos&&!normalizeLegacyModule(doc))return false;
    for(const auto &line:doc.lines){variant+=line;variant+='\n';}
    return true;
}

inline std::set<std::string> floatModeAttributes(const ModuleText &doc,std::string_view mode)
{
    std::set<std::string> attributes;
    for(const auto &line:doc.lines){
        const auto code=rawCode(line);
        if(!begins(code,"attributes #")||code.find(mode)==std::string_view::npos)continue;
        const auto end=code.find(" = ");
        if(end!=std::string_view::npos)attributes.emplace(code.substr(11,end-11));
    }
    return attributes;
}

inline bool hasFloatMode(std::string_view code,std::string_view mode,const std::set<std::string> &attributes)
{
    if(code.find(mode)!=std::string_view::npos)return true;
    const auto at=code.rfind(" #");
    if(at==std::string_view::npos)return false;
    auto tag=code.substr(at+1);const auto end=tag.find_first_of(" \t{");
    return attributes.count(std::string(tag.substr(0,end)))!=0;
}

}
