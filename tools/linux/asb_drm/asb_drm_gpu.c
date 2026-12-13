#include <linux/dma-buf.h>
#include <linux/dma-resv.h>
#include <linux/eventfd.h>
#include <linux/file.h>
#include <linux/hdmi.h>
#include <linux/capability.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/sync_file.h>
#include <linux/uaccess.h>

#include <drm/drm_file.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_prime.h>
#include <drm/drm_property.h>

#include "asb_drm.h"
#include "asb_drm_uapi.h"

struct asb_gpu_object {
	struct drm_gem_object base;
	struct list_head entry;
	struct file *resource;
	void *identity;
	u64 adapter_luid;
	u32 width;
	u32 height;
	u32 format;
	u32 pitch;
};

extern int dxgk_shared_resource_info(struct file *file, u64 *adapter_luid,
				     void **identity);
extern int dxgk_get_render_adapter(u64 *adapter_luid);
extern int dxgk_current_shared_object_info(struct file *shared_file,
					  u32 *device_handle, u32 *object_handle,
					  u64 *adapter_luid);
extern struct file *dxgk_export_sync_file(u32 device, u32 fence, u64 value);

struct dxg_render_client {
	int (*submit)(struct dxg_render_client *, u32, u32, void __user *);
	int (*control)(struct dxg_render_client *, u32, u32, void *);
	void (*close)(struct dxg_render_client *);
};

extern struct dxg_render_client *dxgk_render_open(void);

struct asb_render_file {
	struct mutex lock;
	struct dxg_render_client *client;
};

int asb_gpu_open(struct drm_device *drm, struct drm_file *file)
{
	struct asb_render_file *render;

	if (!drm_is_render_client(file))
		return 0;
	render = kzalloc(sizeof(*render), GFP_KERNEL);
	if (!render)
		return -ENOMEM;
	mutex_init(&render->lock);
	file->driver_priv = render;
	return 0;
}

static struct dxg_render_client *asb_render_client(struct drm_file *file)
{
	struct asb_render_file *render = file->driver_priv;
	struct dxg_render_client *client;
	struct dxg_render_client *(*open_client)(void);

	if (!render)
		return ERR_PTR(-EACCES);
	client = smp_load_acquire(&render->client);
	if (client)
		return client;
	mutex_lock(&render->lock);
	client = render->client;
	if (!client) {
		open_client = symbol_get(dxgk_render_open);
		client = open_client ? open_client() : ERR_PTR(-ENODEV);
		if (!IS_ERR(client))
			smp_store_release(&render->client, client);
		else if (open_client)
			symbol_put(dxgk_render_open);
	}
	mutex_unlock(&render->lock);
	return client;
}

int asb_gpu_render_ioctl(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct drm_asb_gpu_render *args = data;
	struct dxg_render_client *client = asb_render_client(file);

	if (IS_ERR(client))
		return PTR_ERR(client);
	return client->submit(client, args->operation, args->size,
			      u64_to_user_ptr(args->args));
}

int asb_gpu_control_ioctl(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct drm_asb_gpu_control *args = data;
	struct asb_render_file *render = file->driver_priv;
	struct dxg_render_client *client = render ? smp_load_acquire(&render->client) : NULL;

	if (!client || args->size > sizeof(args->payload))
		return -EINVAL;
	return client->control(client, args->device, args->size, args->payload);
}

static int asb_gpu_resource_info(struct file *file, u64 *luid, void **identity)
{
	int (*query)(struct file *, u64 *, void **);
	int ret;

	query = symbol_get(dxgk_shared_resource_info);
	if (!query)
		return -EOPNOTSUPP;
	ret = query(file, luid, identity);
	symbol_put(dxgk_shared_resource_info);
	return ret;
}

static void asb_gpu_free(struct drm_gem_object *obj)
{
	struct asb_gpu_object *gpu = container_of(obj, struct asb_gpu_object, base);
	struct asb_device *asb = to_asb(obj->dev);

	mutex_lock(&asb->gpu_lock);
	list_del(&gpu->entry);
	mutex_unlock(&asb->gpu_lock);
	fput(gpu->resource);
	drm_gem_object_release(obj);
	kfree(gpu);
}

static int asb_gpu_mmap(struct drm_gem_object *obj, struct vm_area_struct *vma)
{
	return -EOPNOTSUPP;
}

static const struct drm_gem_object_funcs asb_gpu_object_funcs = {
	.free = asb_gpu_free,
	.mmap = asb_gpu_mmap,
};

int asb_gpu_query_ioctl(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct drm_asb_gpu_query *args = data;
	struct asb_device *asb = to_asb(drm);
	int (*query)(struct file *, u64 *, void **);
	int (*get_adapter)(u64 *);
	int (*native)(struct file *, u32 *, u32 *, u64 *);
	struct file *(*export_fence)(u32, u32, u64);
	u64 adapter_luid;

	args->version = ASB_DRM_GPU_VERSION;
	args->capabilities = ASB_DRM_GPU_CAP_RESIZE | ASB_DRM_GPU_CAP_HDR10;
	args->max_width = ASB_MAX_WIDTH;
	args->max_height = ASB_MAX_HEIGHT;
	args->adapter_luid = 0;
	get_adapter = symbol_get(dxgk_get_render_adapter);
	if (get_adapter) {
		if (!get_adapter(&adapter_luid)) {
			args->adapter_luid = adapter_luid;
			args->capabilities |= ASB_DRM_GPU_CAP_RENDER_ADAPTER;
		}
		symbol_put(dxgk_get_render_adapter);
	}
	query = symbol_get(dxgk_shared_resource_info);
	if (query) {
		args->capabilities |= ASB_DRM_GPU_CAP_BUFFER_IMPORT |
				      ASB_DRM_GPU_CAP_RGB_FORMATS |
				      ASB_DRM_GPU_CAP_MODIFIERS |
				      ASB_DRM_GPU_CAP_PLANAR_VIDEO;
		symbol_put(dxgk_shared_resource_info);
	}
	native = symbol_get(dxgk_current_shared_object_info);
	if (native) {
		args->capabilities |= ASB_DRM_GPU_CAP_NATIVE_HANDLES;
		symbol_put(dxgk_current_shared_object_info);
	}
	export_fence = symbol_get(dxgk_export_sync_file);
	if (export_fence) {
		args->capabilities |= ASB_DRM_GPU_CAP_SYNC_FILE;
		symbol_put(dxgk_export_sync_file);
	}
	mutex_lock(&asb->gpu_lock);
	if (asb->gpu_presenter) {
		args->capabilities |= ASB_DRM_GPU_CAP_PRESENT;
		if (asb->gpu_scanout)
			args->capabilities |= ASB_DRM_GPU_CAP_SCANOUT;
	}
	mutex_unlock(&asb->gpu_lock);
	return 0;
}

void asb_gpu_update(struct asb_device *asb, struct drm_framebuffer *fb,
                    const struct drm_connector_state *connector)
{
	struct drm_framebuffer *old;

	if (fb && drm_gem_fb_get_obj(fb, 0)->funcs != &asb_gpu_object_funcs)
		fb = NULL;
	if (fb)
		drm_framebuffer_get(fb);
	mutex_lock(&asb->gpu_lock);
	old = asb->gpu_scanout;
	asb->gpu_scanout = fb;
	if (connector) {
		const struct drm_property_blob *blob = connector->hdr_output_metadata;
		const struct hdr_output_metadata *hdr = blob ? blob->data : NULL;
		asb->gpu_scanout_pq = connector->colorspace == DRM_MODE_COLORIMETRY_BT2020_RGB &&
		                      hdr && blob->length == sizeof(*hdr) &&
		                      hdr->hdmi_metadata_type1.eotf == HDMI_EOTF_SMPTE_ST2084;
	}
	++asb->gpu_sequence;
	if (asb->gpu_event)
		eventfd_signal(asb->gpu_event);
	mutex_unlock(&asb->gpu_lock);
	if (old)
		drm_framebuffer_put(old);
}

static void asb_gpu_release_presenter(struct asb_device *asb, struct drm_file *file)
{
	struct eventfd_ctx *event = NULL;

	mutex_lock(&asb->gpu_lock);
	if (asb->gpu_presenter == file) {
		event = asb->gpu_event;
		asb->gpu_event = NULL;
		asb->gpu_presenter = NULL;
		asb->gpu_adapter_luid = 0;
	}
	mutex_unlock(&asb->gpu_lock);
	if (event)
		eventfd_ctx_put(event);
	asb_display_release(asb, file);
}

void asb_gpu_postclose(struct drm_device *drm, struct drm_file *file)
{
	struct asb_render_file *render = file->driver_priv;

	asb_gpu_release_presenter(to_asb(drm), file);
	if (render && render->client) {
		render->client->close(render->client);
		symbol_put(dxgk_render_open);
	}
	kfree(render);
}

void asb_gpu_fini(struct asb_device *asb)
{
	struct eventfd_ctx *event;

	mutex_lock(&asb->gpu_lock);
	event = asb->gpu_event;
	asb->gpu_event = NULL;
	asb->gpu_presenter = NULL;
	asb->gpu_adapter_luid = 0;
	mutex_unlock(&asb->gpu_lock);
	if (event) {
		eventfd_signal(event);
		eventfd_ctx_put(event);
	}
	asb_gpu_update(asb, NULL, NULL);
}

int asb_gpu_present_ioctl(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct drm_asb_gpu_present *args = data;
	struct asb_device *asb = to_asb(drm);
	struct drm_asb_gpu_native native = {
		.fd = args->fence_fd,
	};
	struct eventfd_ctx *event, *old = NULL;
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EACCES;
	if (args->flags || args->reserved || args->adapter_luid || args->event_fd < -1)
		return -EINVAL;
	if (args->event_fd == -1) {
		asb_gpu_release_presenter(asb, file);
		return 0;
	}
	ret = asb_gpu_native_ioctl(drm, &native, file);
	if (ret)
		return ret;
	event = eventfd_ctx_fdget(args->event_fd);
	if (IS_ERR(event))
		return PTR_ERR(event);
	mutex_lock(&asb->gpu_lock);
	if (asb->gpu_presenter &&
	    (asb->gpu_presenter != file ||
	     asb->gpu_adapter_luid != native.adapter_luid)) {
		ret = -EBUSY;
	} else {
		old = asb->gpu_event;
		asb->gpu_event = event;
		asb->gpu_presenter = file;
		asb->gpu_adapter_luid = native.adapter_luid;
		args->adapter_luid = native.adapter_luid;
		eventfd_signal(event);
	}
	mutex_unlock(&asb->gpu_lock);
	if (ret)
		eventfd_ctx_put(event);
	if (old)
		eventfd_ctx_put(old);
	return ret;
}

int asb_gpu_acquire_ioctl(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct drm_asb_gpu_acquire *args = data;
	struct asb_device *asb = to_asb(drm);
	struct asb_gpu_object *gpu;
	struct dma_fence *complete;
	struct drm_gem_object *obj;
	int fd = -1, ret;

	if (args->flags)
		return -EINVAL;
	complete = sync_file_get_fence(args->complete_fd);
	if (!complete)
		return -EINVAL;
	ret = dma_fence_get_status(complete);
	if (ret) {
		if (ret > 0)
			ret = -EINVAL;
		goto out_fence;
	}
	mutex_lock(&asb->gpu_lock);
	if (asb->gpu_presenter != file) {
		ret = -EACCES;
		goto out_unlock;
	}
	if (!asb->gpu_scanout) {
		ret = -ENODATA;
		goto out_unlock;
	}
	if (args->sequence == asb->gpu_sequence) {
		ret = -EAGAIN;
		goto out_unlock;
	}
	obj = drm_gem_fb_get_obj(asb->gpu_scanout, 0);
	gpu = container_of(obj, struct asb_gpu_object, base);
	if (gpu->adapter_luid != asb->gpu_adapter_luid) {
		ret = -EXDEV;
		goto out_unlock;
	}
	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0) {
		ret = fd;
		goto out_unlock;
	}
	ret = dma_resv_lock_interruptible(obj->resv, NULL);
	if (ret)
		goto out_unlock;
	ret = dma_resv_reserve_fences(obj->resv, 1);
	if (!ret) {
		dma_resv_add_fence(obj->resv, complete, DMA_RESV_USAGE_READ);
		args->fd = fd;
		args->width = gpu->width;
		args->height = gpu->height;
		args->format = gpu->format;
		args->flags = asb->gpu_scanout_pq ? ASB_DRM_GPU_SCANOUT_PQ : 0;
		args->pitch = gpu->pitch;
		args->sequence = asb->gpu_sequence;
		args->adapter_luid = gpu->adapter_luid;
		fd_install(fd, get_file(gpu->resource));
		fd = -1;
	}
	dma_resv_unlock(obj->resv);
out_unlock:
	mutex_unlock(&asb->gpu_lock);
	if (fd >= 0)
		put_unused_fd(fd);
out_fence:
	dma_fence_put(complete);
	return ret;
}

int asb_gpu_native_ioctl(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct drm_asb_gpu_native *args = data;
	int (*query)(struct file *, u32 *, u32 *, u64 *);
	struct file *shared_file;
	int ret;

	if (args->flags || args->reserved || args->device_handle || args->object_handle ||
	    args->adapter_luid)
		return -EINVAL;
	shared_file = fget(args->fd);
	if (!shared_file)
		return -EBADF;
	query = symbol_get(dxgk_current_shared_object_info);
	if (query) {
		ret = query(shared_file, &args->device_handle,
			    &args->object_handle, &args->adapter_luid);
		symbol_put(dxgk_current_shared_object_info);
	} else {
		ret = -EOPNOTSUPP;
	}
	fput(shared_file);
	return ret;
}

int asb_gpu_sync_file_ioctl(struct drm_device *drm, void *data,
			    struct drm_file *file)
{
	const struct drm_asb_gpu_sync_file *args = data;
	struct file *(*export_fence)(u32, u32, u64);
	struct file *sync;
	int fd;

	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0)
		return fd;
	export_fence = symbol_get(dxgk_export_sync_file);
	if (!export_fence) {
		put_unused_fd(fd);
		return -EOPNOTSUPP;
	}
	sync = export_fence(args->device_handle, args->fence_handle, args->value);
	symbol_put(dxgk_export_sync_file);
	if (IS_ERR(sync)) {
		put_unused_fd(fd);
		return PTR_ERR(sync);
	}
	fd_install(fd, sync);
	return fd;
}

static unsigned int asb_gpu_format_cpp(u32 format)
{
	switch (format) {
	case DRM_FORMAT_XRGB8888:
	case DRM_FORMAT_ARGB8888:
	case DRM_FORMAT_XBGR8888:
	case DRM_FORMAT_ABGR8888:
	case DRM_FORMAT_ABGR2101010:
	case DRM_FORMAT_XBGR2101010:
	case DRM_FORMAT_GR1616:
	case DRM_FORMAT_GR1616F:
	case DRM_FORMAT_R32F:
		return 4;
	case DRM_FORMAT_ABGR16161616:
	case DRM_FORMAT_XBGR16161616:
	case DRM_FORMAT_ABGR16161616F:
	case DRM_FORMAT_XBGR16161616F:
	case DRM_FORMAT_GR3232F:
		return 8;
	case DRM_FORMAT_ABGR32323232F:
		return 16;
	case DRM_FORMAT_RGB565:
	case DRM_FORMAT_ARGB1555:
	case DRM_FORMAT_XRGB1555:
	case DRM_FORMAT_ARGB4444:
	case DRM_FORMAT_XRGB4444:
	case DRM_FORMAT_RGBA4444:
	case DRM_FORMAT_GR88:
	case DRM_FORMAT_P010:
	case DRM_FORMAT_R16:
	case DRM_FORMAT_R16F:
		return 2;
	case DRM_FORMAT_R8:
	case DRM_FORMAT_NV12:
		return 1;
	default:
		return 0;
	}
}

int asb_gpu_import_ioctl(struct drm_device *drm, void *data,
			struct drm_file *file)
{
	struct drm_asb_gpu_import *args = data;
	struct asb_device *asb = to_asb(drm);
	unsigned int cpp = asb_gpu_format_cpp(args->format);
	bool planar = args->format == DRM_FORMAT_NV12 || args->format == DRM_FORMAT_P010;
	u64 size;
	struct asb_gpu_object *gpu;
	struct file *resource;
	void *identity;
	u64 luid;
	int ret;

	if (args->flags || args->handle || args->adapter_luid ||
	    !args->width || args->width > ASB_MAX_WIDTH ||
	    !args->height || args->height > ASB_MAX_HEIGHT ||
	    !cpp || args->pitch < args->width * cpp ||
	    args->pitch > ALIGN(ASB_MAX_WIDTH * cpp, 256) ||
	    args->pitch % cpp)
		return -EINVAL;
	if (planar && ((args->width | args->height) & 1 || args->pitch % 256))
		return -EINVAL;
	size = (u64)args->pitch * (args->height + (planar ? args->height / 2 : 0));

	resource = fget(args->fd);
	if (!resource)
		return -EBADF;
	ret = asb_gpu_resource_info(resource, &luid, &identity);
	if (ret)
		goto out_file;

	mutex_lock(&asb->gpu_lock);
	list_for_each_entry(gpu, &asb->gpu_objects, entry) {
		if (gpu->identity != identity)
			continue;
		if (gpu->width != args->width || gpu->height != args->height ||
		    gpu->format != args->format || gpu->pitch != args->pitch) {
			ret = -EINVAL;
			goto out_unlock;
		}
		if (kref_get_unless_zero(&gpu->base.refcount))
			goto found;
	}

	gpu = kzalloc(sizeof(*gpu), GFP_KERNEL);
	if (!gpu) {
		ret = -ENOMEM;
		goto out_unlock;
	}
	drm_gem_private_object_init(drm, &gpu->base, PAGE_ALIGN(size));
	gpu->base.funcs = &asb_gpu_object_funcs;
	gpu->resource = get_file(resource);
	gpu->identity = identity;
	gpu->adapter_luid = luid;
	gpu->width = args->width;
	gpu->height = args->height;
	gpu->format = args->format;
	gpu->pitch = args->pitch;
	list_add(&gpu->entry, &asb->gpu_objects);

found:
	mutex_unlock(&asb->gpu_lock);
	ret = drm_gem_handle_create(file, &gpu->base, &args->handle);
	if (!ret)
		args->adapter_luid = gpu->adapter_luid;
	drm_gem_object_put(&gpu->base);
	goto out_file;

out_unlock:
	mutex_unlock(&asb->gpu_lock);
out_file:
	fput(resource);
	return ret;
}

int asb_gpu_export_ioctl(struct drm_device *drm, void *data,
			struct drm_file *file)
{
	struct drm_asb_gpu_export *args = data;
	struct drm_gem_object *obj;
	struct asb_gpu_object *gpu;
	struct dma_buf *dma_buf;
	int fd;

	if ((args->flags & ~ASB_DRM_GPU_EXPORT_PRIME_FD) || args->reserved)
		return -EINVAL;
	if (args->flags & ASB_DRM_GPU_EXPORT_PRIME_FD) {
		if (args->handle)
			return -EINVAL;
		dma_buf = dma_buf_get(args->fd);
		if (IS_ERR(dma_buf))
			return PTR_ERR(dma_buf);
		obj = drm_gem_prime_import(drm, dma_buf);
		dma_buf_put(dma_buf);
		if (IS_ERR(obj))
			return PTR_ERR(obj);
	} else {
		obj = drm_gem_object_lookup(file, args->handle);
		if (!obj)
			return -ENOENT;
	}
	if (obj->funcs != &asb_gpu_object_funcs) {
		fd = -EINVAL;
		goto out;
	}
	gpu = container_of(obj, struct asb_gpu_object, base);
	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0)
		goto out;
	args->fd = fd;
	args->width = gpu->width;
	args->height = gpu->height;
	args->format = gpu->format;
	args->pitch = gpu->pitch;
	args->adapter_luid = gpu->adapter_luid;
	fd_install(fd, get_file(gpu->resource));
	fd = 0;
out:
	drm_gem_object_put(obj);
	return fd;
}

struct drm_framebuffer *asb_fb_create(struct drm_device *drm,
				    struct drm_file *file,
				    const struct drm_format_info *info,
				    const struct drm_mode_fb_cmd2 *cmd)
{
	struct drm_framebuffer *fb;
	struct drm_gem_object *obj;
	struct asb_gpu_object *gpu;

	bool has_modifier = cmd->flags & DRM_MODE_FB_MODIFIERS;
	u64 modifier = has_modifier ? cmd->modifier[0] : DRM_FORMAT_MOD_INVALID;

	fb = drm_gem_fb_create(drm, file, info, cmd);
	if (IS_ERR(fb))
		return fb;
	obj = drm_gem_fb_get_obj(fb, 0);
	if (obj->funcs != &asb_gpu_object_funcs) {
		if (!has_modifier || modifier == DRM_FORMAT_MOD_LINEAR)
			return fb;
		drm_framebuffer_put(fb);
		return ERR_PTR(-EINVAL);
	}
	gpu = container_of(obj, struct asb_gpu_object, base);
	if (gpu->format == DRM_FORMAT_NV12 || gpu->format == DRM_FORMAT_P010) {
		drm_framebuffer_put(fb);
		return ERR_PTR(-EINVAL);
	}
	if ((!has_modifier || modifier == ASB_DRM_FORMAT_MOD_D3D12) &&
	    !(cmd->flags & ~DRM_MODE_FB_MODIFIERS) && !cmd->offsets[0] &&
	    cmd->width == gpu->width && cmd->height == gpu->height &&
	    cmd->pixel_format == gpu->format && cmd->pitches[0] == gpu->pitch)
		return fb;
	drm_framebuffer_put(fb);
	return ERR_PTR(-EINVAL);
}
