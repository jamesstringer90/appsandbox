#include <ntddk.h>
#include <wdf.h>
#include <initguid.h>
#include <usbiodef.h>
#include <usb.h>
#include <usbioctl.h>
#include <wdfusb.h>
#include <udecx.h>
#include <ntstrsafe.h>
#include <bcrypt.h>
#include "AppSandboxPad.h"

#ifndef ASB_PAD_VID
#define ASB_PAD_VID 0xffff
#define ASB_PAD_PID 0x4153
#else
C_ASSERT(ASB_PAD_VID>0 && ASB_PAD_VID<0xffff);
#endif
C_ASSERT(ASB_PAD_PID>0 && ASB_PAD_PID<=0xffff);

typedef struct {
    UDECXUSBDEVICE usb;
    WDFQUEUE control,in,out;
    ULONG id;
    UCHAR global,report,metadata,offset,waiting,active,hello,dirty,guide,power,ready;
    ULONGLONG next,started;
    AsbPadState state;
} Port;

typedef struct {
    WDFWAITLOCK mutex;
    WDFSPINLOCK lock;
    WDFFILEOBJECT owner;
    Port ports[ASB_PAD_COUNT];
    AsbPadFeedback feedback;
} Bus;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(Bus,bus_context)
typedef struct { Port *port; } Endpoint;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(Endpoint,endpoint_context)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD add_device;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL control;
EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL transfer;
EVT_UDECX_USB_ENDPOINT_RESET reset_endpoint;
EVT_UDECX_WDF_DEVICE_QUERY_USB_CAPABILITY query_capability;
EVT_WDF_FILE_CLEANUP cleanup;

#pragma pack(push,1)
typedef struct {
    USHORT header,major,minor;
    UCHAR reserved[8];
    USHORT size,offsets[11];
    UCHAR firmware[6],up[7],down[6],name_count;
    USHORT length;
    CHAR name[26];
    UCHAR interfaces;
    GUID ids[5];
    UCHAR messages;
    struct {
        USHORT size;
        UCHAR type;
        USHORT length,version,flags;
        UCHAR reserved[14];
    } message[2];
} Metadata;
#pragma pack(pop)

static const Metadata metadata = {
    16,1,0,{0},sizeof(Metadata),
    {FIELD_OFFSET(Metadata,messages)-FIELD_OFFSET(Metadata,offsets),22,27,28,35,41,70,0,0,0,0},
    {1,1,0,0,0,0},{6,1,2,3,4,6,7},{5,1,4,5,6,10},1,26,{'W','i','n','d','o','w','s','.','X','b','o','x','.','I','n','p','u','t','.','G','a','m','e','p','a','d'},5,
    {
        {0x9776ff56,0x9bfd,0x4581,{0xad,0x45,0xb6,0x45,0xbb,0xa5,0x26,0xd6}},
        {0x082e402c,0x07df,0x45e1,{0xa5,0xab,0xa3,0x12,0x7a,0xf1,0x97,0xb5}},
        {0xb8f31fe7,0x7386,0x40e9,{0xa9,0xf8,0x2f,0x21,0x26,0x3a,0xcf,0xb7}},
        {0xecddd2fe,0xd387,0x4294,{0xbd,0x96,0x1a,0x71,0x2e,0x3d,0xc7,0x7d}},
        {0x7a34ce77,0x7de2,0x45c6,{0x8c,0xa4,0x00,0x42,0xc0,0x8b,0xd9,0x4a}}
    },
    2,{{23,32,32,1,16,{0}},{23,9,9,1,8,{0}}}
};
C_ASSERT(sizeof(Metadata)==214);
C_ASSERT(sizeof(AsbPadState)==14);

static UCHAR sequence(UCHAR *n)
{
    if (!++*n) ++*n;
    return *n;
}

static ULONGLONG milliseconds(void)
{
    return KeQueryInterruptTime()/10000;
}

static void command(Bus *bus,Port *p,const UCHAR *data,ULONG size)
{
    ULONG slot=(ULONG)(p-bus->ports);
    while (size>=4) {
        ULONG bytes=data[3]+4;
        if (bytes>size || (data[1]&0x87)) break;
        switch (data[0]) {
        case 4:
            p->hello=0;
            p->offset=p->waiting=0;
            p->metadata=sequence(&p->global);
            break;
        case 1:
            if (p->metadata && bytes==13 && data[5]==4 && data[2]==p->metadata && data[7]<=sizeof(metadata) && !data[8]) {
                p->offset=data[7];
                p->waiting=0;
            }
            break;
        case 5:
            if (bytes<5 || data[4]==3 || data[4]==6) break;
            if (data[4]==0 || data[4]==1 || data[4]==4 || data[4]==7) {
                p->hello=p->metadata=0;
                p->power=data[4];
                p->active=(data[4]==0);
                p->ready=p->guide=0;
                p->dirty=1;
                p->started=milliseconds();
                p->next=0;
            }
            if (data[4]!=0) {
                bus->feedback.motors[slot].duration=0;
                ++bus->feedback.motors[slot].sequence;
            }
            break;
        case 9:
            if (p->active && bytes==13 && data[4]==0) {
                if (!p->ready) { p->ready=1;p->dirty=1; }
                RtlCopyMemory(&bus->feedback.motors[slot].mask,data+5,8);
                ++bus->feedback.motors[slot].sequence;
            }
            break;
        }
        data+=bytes;
        size-=bytes;
    }
}

static ULONG packet(Port *p,UCHAR *out,ULONGLONG now)
{
    RtlZeroMemory(out,64);
    out[1]=0x20;
    if (p->metadata) {
        if (p->waiting && now<p->next) return 0;
        if (p->waiting) {
            p->offset=0;
            p->metadata=sequence(&p->global);
        }
        UCHAR length=(UCHAR)min(58,sizeof(metadata)-p->offset);
        UCHAR offset=p->offset?p->offset:sizeof(metadata);
        out[0]=4;
        out[1]=p->offset?0xa0:0xe0;
        out[2]=p->metadata;
        if (offset>=128) {
            out[3]=length;
            out[4]=offset|0x80;
            out[5]=offset>>7;
        } else {
            out[3]=length|0x80;
            out[5]=offset;
        }
        if (!length) p->metadata=0;
        else {
            RtlCopyMemory(out+6,(const UCHAR *)&metadata+p->offset,length);
            p->waiting=(!p->offset || p->offset+length==sizeof(metadata));
            if (p->waiting) { out[1]|=0x10;p->next=now+100; }
            p->offset+=length;
        }
        return length+6;
    }
    if (now>=p->next) {
        if (p->hello) {
            out[0]=2;out[3]=28;
            RtlCopyMemory(out+4,&p->id,4);
            out[8]=0xfb;out[9]=0xff;
            out[12]=(ASB_PAD_VID&255);out[13]=ASB_PAD_VID>>8;
            out[14]=(ASB_PAD_PID&255);out[15]=ASB_PAD_PID>>8;
            out[16]=out[24]=out[26]=out[28]=out[30]=1;
            p->next=now+500;
        } else {
            out[0]=3;out[3]=4;
            out[4]=p->power>=4?0:0x80;
            out[5]=p->active;
            if (p->ready) p->dirty=1;
            p->next=now+(now-p->started<10000?1000:20000);
            if (p->power==7) { p->hello=1;p->next=now+100; }
            if (p->power==4) p->next=MAXULONGLONG;
        }
        out[2]=sequence(&p->global);
        return out[3]+4;
    }
    if (!p->ready) return 0;
    if (p->guide!=((p->state.buttons>>14)&1)) {
        p->guide=(p->state.buttons>>14)&1;
        out[0]=7;out[2]=sequence(&p->global);out[3]=2;out[4]=p->guide;out[5]=0x5b;
        return 6;
    }
    if (!p->dirty) return 0;
    p->dirty=0;
    out[0]=32;out[1]=0;out[2]=sequence(&p->report);out[3]=32;
    RtlCopyMemory(out+4,&p->state,sizeof(p->state));
    out[4]=(UCHAR)(p->state.buttons<<2);
    out[5]=(UCHAR)(p->state.buttons>>6);
    out[18]=(UCHAR)(p->state.buttons>>15);
    return 36;
}

static void pump(Bus *bus,Port *p)
{
    for (int i=0;i<8;++i) {
        UCHAR bytes[64];
        WDFREQUEST req;
        WdfSpinLockAcquire(bus->lock);
        ULONGLONG now=milliseconds();
        if ((now<p->next && !(p->metadata && !p->waiting) && !(p->ready && p->dirty)) ||
            !NT_SUCCESS(WdfIoQueueRetrieveNextRequest(p->in,&req))) {
            WdfSpinLockRelease(bus->lock);
            break;
        }
        ULONG size=packet(p,bytes,now);
        WdfSpinLockRelease(bus->lock);
        if (!size) {
            if (!NT_SUCCESS(WdfRequestRequeue(req))) UdecxUrbCompleteWithNtStatus(req,STATUS_CANCELLED);
            break;
        }
        PUCHAR buffer=NULL;
        ULONG length;
        NTSTATUS status=UdecxUrbRetrieveBuffer(req,&buffer,&length);
        if (NT_SUCCESS(status) && length>=size) {
            RtlCopyMemory(buffer,bytes,size);
            UdecxUrbSetBytesCompleted(req,size);
        } else if (NT_SUCCESS(status)) status=STATUS_BUFFER_TOO_SMALL;
        UdecxUrbCompleteWithNtStatus(req,status);
    }
}

void transfer(WDFQUEUE q,WDFREQUEST req,size_t out,size_t in,ULONG code)
{
    UNREFERENCED_PARAMETER(out);
    UNREFERENCED_PARAMETER(in);
    Port *p=endpoint_context(q)->port;
    Bus *bus=bus_context(WdfIoQueueGetDevice(q));
    PUCHAR buffer=NULL;
    ULONG length=0;
    NTSTATUS result=code==IOCTL_INTERNAL_USB_SUBMIT_URB?UdecxUrbRetrieveBuffer(req,&buffer,&length):STATUS_INVALID_DEVICE_REQUEST;
    if (NT_SUCCESS(result) && q==p->control) {
        WDF_USB_CONTROL_SETUP_PACKET setup;
        result=UdecxUrbRetrieveControlSetupPacket(req,&setup);
        if (NT_SUCCESS(result) && setup.Packet.bRequest==0x90 && setup.Packet.wIndex.Value==4 &&
            setup.Packet.bm.Request.Dir==BMREQUEST_DEVICE_TO_HOST) {
            static const UCHAR compatible[40]={40,0,0,0,0,1,4,0,1,0,0,0,0,0,0,0,0,1,'X','G','I','P','1','0'};
            length=min(length,sizeof(compatible));
            RtlCopyMemory(buffer,compatible,length);
        } else result=STATUS_NOT_SUPPORTED;
    } else if (NT_SUCCESS(result)) {
        WdfSpinLockAcquire(bus->lock);
        command(bus,p,buffer,length);
        WdfSpinLockRelease(bus->lock);
    }
    if (NT_SUCCESS(result)) UdecxUrbSetBytesCompleted(req,length);
    UdecxUrbCompleteWithNtStatus(req,result);
}

void reset_endpoint(UDECXUSBENDPOINT endpoint,WDFREQUEST request)
{
    UNREFERENCED_PARAMETER(endpoint);
    WdfRequestComplete(request,STATUS_SUCCESS);
}

static NTSTATUS endpoint(WDFDEVICE device,Port *p,WDFQUEUE *queue,UCHAR address)
{
    WDF_IO_QUEUE_CONFIG config;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_IO_QUEUE_CONFIG_INIT(&config,address==0x81?WdfIoQueueDispatchManual:WdfIoQueueDispatchSequential);
    if (address!=0x81) config.EvtIoInternalDeviceControl=transfer;
    config.PowerManaged=WdfFalse;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs,Endpoint);
    NTSTATUS status=WdfIoQueueCreate(device,&config,&attrs,queue);
    if (!NT_SUCCESS(status)) return status;
    endpoint_context(*queue)->port=p;
    PUDECXUSBENDPOINT_INIT init=UdecxUsbSimpleEndpointInitAllocate(p->usb);
    if (!init) return STATUS_INSUFFICIENT_RESOURCES;
    UDECX_USB_ENDPOINT_CALLBACKS callbacks;
    UDECX_USB_ENDPOINT_CALLBACKS_INIT(&callbacks,reset_endpoint);
    UdecxUsbEndpointInitSetCallbacks(init,&callbacks);
    UdecxUsbEndpointInitSetEndpointAddress(init,address);
    UDECXUSBENDPOINT ep;
    status=UdecxUsbEndpointCreate(&init,WDF_NO_OBJECT_ATTRIBUTES,&ep);
    if (init) UdecxUsbEndpointInitFree(init);
    if (NT_SUCCESS(status)) UdecxUsbEndpointSetWdfIoQueue(ep,*queue);
    return status;
}

static NTSTATUS remove_port(Port *p)
{
    if (p->usb) {
        NTSTATUS result=UdecxUsbDevicePlugOutAndDelete(p->usb);
        if (!NT_SUCCESS(result)) return result;
    }
    if (p->in) WdfObjectDelete(p->in);
    if (p->out) WdfObjectDelete(p->out);
    if (p->control) WdfObjectDelete(p->control);
    RtlZeroMemory(p,sizeof(*p));
    return STATUS_SUCCESS;
}

static NTSTATUS connect_port(WDFDEVICE device,Port *p,ULONG slot)
{
    static UCHAR descriptor[]={18,1,0,2,0xff,0x47,0xd0,64,(ASB_PAD_VID&255),ASB_PAD_VID>>8,
        (ASB_PAD_PID&255),ASB_PAD_PID>>8,0,1,1,2,3,1};
    UCHAR config[]={9,2,32,0,1,1,0,0x80,50,9,4,0,0,2,0xff,0x47,0xd0,0,
        7,5,1,3,64,0,4,7,5,0x81,3,64,0,4};
    UCHAR os[]={18,3,'M',0,'S',0,'F',0,'T',0,'1',0,'0',0,'0',0,0x90,0};
    UCHAR lang[]={4,3,9,4};
    DECLARE_CONST_UNICODE_STRING(company,L"AppSandbox");
    DECLARE_CONST_UNICODE_STRING(product,L"App Sandbox Virtual Gamepad");
    WCHAR text[33];
    UNICODE_STRING serial;
    NTSTATUS status=BCryptGenRandom(NULL,(PUCHAR)&p->id,sizeof(p->id),BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (!NT_SUCCESS(status)) return status;
    status=RtlStringCchPrintfW(text,RTL_NUMBER_OF(text),L"00000000000000000000FFFB%08X",p->id);
    if (!NT_SUCCESS(status)) return status;
    RtlInitUnicodeString(&serial,text);
    PUDECXUSBDEVICE_INIT init=UdecxUsbDeviceInitAllocate(device);
    if (!init) return STATUS_INSUFFICIENT_RESOURCES;
    UdecxUsbDeviceInitSetSpeed(init,UdecxUsbFullSpeed);
    UdecxUsbDeviceInitSetEndpointsType(init,UdecxEndpointTypeSimple);
    status=UdecxUsbDeviceInitAddDescriptor(init,descriptor,sizeof(descriptor));
    if (NT_SUCCESS(status)) status=UdecxUsbDeviceInitAddDescriptor(init,config,sizeof(config));
    if (NT_SUCCESS(status)) status=UdecxUsbDeviceInitAddStringDescriptorRaw(init,lang,sizeof(lang),0,0);
    if (NT_SUCCESS(status)) status=UdecxUsbDeviceInitAddStringDescriptorRaw(init,os,sizeof(os),0xee,0);
    if (NT_SUCCESS(status)) status=UdecxUsbDeviceInitAddStringDescriptor(init,&company,1,0x409);
    if (NT_SUCCESS(status)) status=UdecxUsbDeviceInitAddStringDescriptor(init,&product,2,0x409);
    if (NT_SUCCESS(status)) status=UdecxUsbDeviceInitAddStringDescriptor(init,&serial,3,0x409);
    if (NT_SUCCESS(status)) status=UdecxUsbDeviceCreate(&init,WDF_NO_OBJECT_ATTRIBUTES,&p->usb);
    if (init) UdecxUsbDeviceInitFree(init);
    if (NT_SUCCESS(status)) status=endpoint(device,p,&p->control,0);
    if (NT_SUCCESS(status)) status=endpoint(device,p,&p->out,1);
    if (NT_SUCCESS(status)) status=endpoint(device,p,&p->in,0x81);
    if (NT_SUCCESS(status)) {
        UDECX_USB_DEVICE_PLUG_IN_OPTIONS options;
        UDECX_USB_DEVICE_PLUG_IN_OPTIONS_INIT(&options);
        options.Usb20PortNumber=slot+1;
        p->hello=1;
        status=UdecxUsbDevicePlugIn(p->usb,&options);
    }
    if (!NT_SUCCESS(status)) {
        if (p->usb) { WdfObjectDelete(p->usb);p->usb=NULL; }
        remove_port(p);
    }
    return status;
}

void cleanup(WDFFILEOBJECT file)
{
    Bus *bus=bus_context(WdfFileObjectGetDevice(file));
    WdfWaitLockAcquire(bus->mutex,NULL);
    if (bus->owner==file) {
        for (ULONG i=0;i<ASB_PAD_COUNT;++i) remove_port(&bus->ports[i]);
        RtlZeroMemory(&bus->feedback,sizeof(bus->feedback));
        bus->owner=NULL;
    }
    WdfWaitLockRelease(bus->mutex);
}

void control(WDFQUEUE queue,WDFREQUEST req,size_t out,size_t in,ULONG code)
{
    WDFDEVICE device=WdfIoQueueGetDevice(queue);
    Bus *bus=bus_context(device);
    if (code!=ASB_PAD_UPDATE && code!=ASB_PAD_POLL) {
        if (!UdecxWdfDeviceTryHandleUserIoctl(device,req)) WdfRequestComplete(req,STATUS_INVALID_DEVICE_REQUEST);
        return;
    }
    WDFFILEOBJECT file=WdfRequestGetFileObject(req);
    if (!file || !SeSinglePrivilegeCheck(RtlConvertLongToLuid(SE_TCB_PRIVILEGE),UserMode)) {
        WdfRequestComplete(req,STATUS_ACCESS_DENIED);
        return;
    }
    NTSTATUS result=STATUS_SUCCESS;
    ULONG_PTR count=0;
    WdfWaitLockAcquire(bus->mutex,NULL);
    if (bus->owner && bus->owner!=file) result=STATUS_DEVICE_BUSY;
    else if (code==ASB_PAD_UPDATE) {
        AsbPadUpdate *update;
        result=WdfRequestRetrieveInputBuffer(req,sizeof(*update),(PVOID *)&update,NULL);
        if (NT_SUCCESS(result)) {
            if (in!=sizeof(*update) || update->version!=ASB_PAD_VERSION || update->slot>=ASB_PAD_COUNT ||
                update->connected>1 || update->state.left_trigger>1023 || update->state.right_trigger>1023)
                result=STATUS_INVALID_PARAMETER;
            else {
                bus->owner=file;
                Port *p=&bus->ports[update->slot];
                if (!update->connected) {
                    result=remove_port(p);
                    RtlZeroMemory(&bus->feedback.motors[update->slot],sizeof(bus->feedback.motors[0]));
                } else {
                    if (!p->usb) result=connect_port(device,p,update->slot);
                    if (NT_SUCCESS(result)) {
                        WdfSpinLockAcquire(bus->lock);
                        if (!RtlEqualMemory(&p->state,&update->state,sizeof(p->state))) {
                            p->dirty=1;
                            p->state=update->state;
                        }
                        WdfSpinLockRelease(bus->lock);
                        pump(bus,p);
                    }
                }
            }
        }
    } else {
        AsbPadFeedback *feedback;
        result=WdfRequestRetrieveOutputBuffer(req,sizeof(*feedback),(PVOID *)&feedback,NULL);
        if (NT_SUCCESS(result) && out>=sizeof(*feedback)) {
            for (ULONG i=0;i<ASB_PAD_COUNT;++i) if (bus->ports[i].usb) pump(bus,&bus->ports[i]);
            WdfSpinLockAcquire(bus->lock);
            *feedback=bus->feedback;
            feedback->version=ASB_PAD_VERSION;
            for (ULONG i=0;i<ASB_PAD_COUNT;++i) if (bus->ports[i].ready && bus->ports[i].report) feedback->active|=1u<<i;
            WdfSpinLockRelease(bus->lock);
            count=sizeof(*feedback);
        }
    }
    WdfWaitLockRelease(bus->mutex);
    WdfRequestCompleteWithInformation(req,result,count);
}

NTSTATUS query_capability(WDFDEVICE device,PGUID type,ULONG length,PVOID data,PULONG written)
{
    UNREFERENCED_PARAMETER(device);
    UNREFERENCED_PARAMETER(type);
    UNREFERENCED_PARAMETER(length);
    UNREFERENCED_PARAMETER(data);
    *written=0;
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS add_device(WDFDRIVER driver,PWDFDEVICE_INIT init)
{
    UNREFERENCED_PARAMETER(driver);
    NTSTATUS status;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_FILEOBJECT_CONFIG files;
    WDF_FILEOBJECT_CONFIG_INIT(&files,WDF_NO_EVENT_CALLBACK,WDF_NO_EVENT_CALLBACK,cleanup);
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ExecutionLevel=WdfExecutionLevelPassive;
    WdfDeviceInitSetFileObjectConfig(init,&files,&attributes);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,Bus);
    WDFDEVICE device;
    status=UdecxInitializeWdfDeviceInit(init);
    if (!NT_SUCCESS(status)) return status;
    DECLARE_UNICODE_STRING_SIZE(name,64);
    for (ULONG number=0;;++number) {
        status=RtlUnicodeStringPrintf(&name,L"\\Device\\USBFDO-%u",number);
        if (!NT_SUCCESS(status)) return status;
        status=WdfDeviceInitAssignName(init,&name);
        if (!NT_SUCCESS(status)) return status;
        status=WdfDeviceCreate(&init,&attributes,&device);
        if (status==STATUS_OBJECT_NAME_COLLISION && number<1024) continue;
        if (!NT_SUCCESS(status)) return status;
        status=RtlUnicodeStringPrintf(&name,L"\\DosDevices\\HCD%u",number);
        if (!NT_SUCCESS(status)) return status;
        status=WdfDeviceCreateSymbolicLink(device,&name);
        if (!NT_SUCCESS(status)) return status;
        break;
    }
    DECLARE_CONST_UNICODE_STRING(reference,L"USBHCD");
    status=WdfDeviceCreateDeviceInterface(device,&GUID_DEVINTERFACE_USB_HOST_CONTROLLER,&reference);
    if (!NT_SUCCESS(status)) return status;
    Bus *bus=bus_context(device);
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject=device;
    status=WdfWaitLockCreate(&attributes,&bus->mutex);
    if (!NT_SUCCESS(status)) return status;
    status=WdfSpinLockCreate(&attributes,&bus->lock);
    if (!NT_SUCCESS(status)) return status;
    UDECX_WDF_DEVICE_CONFIG config;
    UDECX_WDF_DEVICE_CONFIG_INIT(&config,query_capability);
    config.NumberOfUsb20Ports=ASB_PAD_COUNT;
    status=UdecxWdfDeviceAddUsbDeviceEmulation(device,&config);
    if (!NT_SUCCESS(status)) return status;
    WDF_IO_QUEUE_CONFIG q;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&q,WdfIoQueueDispatchParallel);
    q.EvtIoDeviceControl=control;
    q.PowerManaged=WdfFalse;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ExecutionLevel=WdfExecutionLevelPassive;
    status=WdfIoQueueCreate(device,&q,&attributes,NULL);
    if (!NT_SUCCESS(status)) return status;
    return WdfDeviceCreateDeviceInterface(device,&ASB_PAD_INTERFACE,NULL);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT object,PUNICODE_STRING registry)
{
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config,add_device);
    return WdfDriverCreate(object,registry,WDF_NO_OBJECT_ATTRIBUTES,&config,WDF_NO_HANDLE);
}
