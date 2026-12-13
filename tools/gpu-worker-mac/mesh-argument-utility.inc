R"metal(
#include <metal_stdlib>
using namespace metal;
struct MeshRecord {
    uint threadgroupsPerGrid[3];
    uint pad;
    uint uniforms[6];
    uint unused[2];
    uint4 captureHeader;
};
struct AddressRange { ulong address,length; };
struct Layout {
    uint strideWords, dynamicIndex, indexWord, rangeCount, minimumVertices, overlap;
    CaptureLayout capture;
    uint patchWidth;
};

kernel void convert_mesh_arguments(device uint* draws [[buffer(0)]],
    constant uint* uniforms [[buffer(1)]], device MeshRecord* output [[buffer(2)]],
    constant Layout& layout [[buffer(3)]],
    device const AddressRange* ranges [[buffer(6)]],
    uint tid [[thread_position_in_grid]]) {
    device uint* draw=draws+ulong(tid)*layout.strideWords;
    if(layout.patchWidth)draw[0]-=draw[0]%layout.patchWidth;
    device MeshRecord& dst=output[tid];
    for(uint n=0;n<6;n++)dst.uniforms[n]=uniforms[n];
    bool valid=draw[0]>=layout.minimumVertices && draw[1]!=0;
    if(valid && layout.dynamicIndex) {
        device const uint* view=draw+layout.indexWord;
        const uint element=view[3]==42?4:view[3]==57?2:0;
        if(!element)valid=false;
        else {
            const ulong address=ulong(view[0])|(ulong(view[1])<<32);
            const uint size=view[2];
            valid=address==0&&size==0;
            if(!valid){
                for(uint i=0;i<layout.rangeCount;i++){
                    const auto range=ranges[i];
                    if(address>=range.address&&address-range.address<=range.length&&
                       size<=range.length-(address-range.address)){
                        valid=true;break;
                    }
                }
                valid=valid&&!(address%element)&&ulong(draw[2])*element<=size&&
                    ulong(draw[0])*element<=size-ulong(draw[2])*element;
            }
            if(valid){
                dst.uniforms[0]=(dst.uniforms[0]&0xffff0000)|(view[3]==42?2:1);
                dst.uniforms[4]=uint(address);dst.uniforms[5]=uint(address>>32);
            }
        }
    }
    if(layout.capture.vertices){
        const uint primitives=valid?(draw[0]-layout.overlap)/(layout.minimumVertices-layout.overlap):0;
        dst.captureHeader=stream_capture_header(layout.capture,primitives,draw[1]);
    }
    if(!valid){
        dst.threadgroupsPerGrid[0]=dst.threadgroupsPerGrid[1]=dst.threadgroupsPerGrid[2]=0;
        return;
    }
    const uint topology=(uniforms[0]>>16)&255;
    const uint stride=uniforms[1]>>16;
    const uint overlap=topology==7?layout.overlap:topology==4?2:topology==2?1:0;
    dst.threadgroupsPerGrid[0]=(draw[0]-overlap+stride-1)/stride;
    dst.threadgroupsPerGrid[1]=draw[1];
    dst.threadgroupsPerGrid[2]=1;
}
)metal"
