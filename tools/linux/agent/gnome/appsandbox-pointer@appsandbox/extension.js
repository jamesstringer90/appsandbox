import Gio from 'gi://Gio';
import GLib from 'gi://GLib';
import Mtk from 'gi://Mtk';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import {Extension} from 'resource:///org/gnome/shell/extensions/extension.js';

export default class AppSandboxPointer extends Extension {
    enable() {
        this._uid = new Gio.Credentials().get_unix_user();
        this._files = [];
        this._service = new Gio.SocketService({active: false});
        try {
            this._pointerFile = this._listen('appsandbox-pointer.sock');
            try {
                this._textFile = this._listen('appsandbox-text.sock');
                this._cancel = new Gio.Cancellable();
            } catch (error) {
                console.warn('AppSandbox text input unavailable', error);
            }
            this._incoming = this._service.connect('incoming',
                (_service, connection, source) => this._accept(connection, source));
            this._service.start();
        } catch (error) {
            this.disable();
            throw error;
        }
    }

    _listen(name) {
        const path = GLib.build_filenamev([GLib.get_user_runtime_dir(), name]);
        const file = Gio.File.new_for_path(path);
        let info;
        try {
            info = file.query_info('unix::uid,unix::mode',
                Gio.FileQueryInfoFlags.NOFOLLOW_SYMLINKS, null);
        } catch (error) {
            if (!error.matches(Gio.IOErrorEnum, Gio.IOErrorEnum.NOT_FOUND))
                throw error;
        }
        if (info) {
            if (info.get_attribute_uint32('unix::uid') !== this._uid ||
                (info.get_attribute_uint32('unix::mode') & 0o170000) !== 0o140000)
                throw new Error(`Invalid AppSandbox socket: ${path}`);
            file.delete(null);
        }

        this._service.add_address(Gio.UnixSocketAddress.new(path),
            Gio.SocketType.STREAM, Gio.SocketProtocol.DEFAULT, file);
        this._files.push(file);
        file.set_attribute_uint32('unix::mode', 0o600,
            Gio.FileQueryInfoFlags.NOFOLLOW_SYMLINKS, null);
        return file;
    }

    disable() {
        this._cancel?.cancel();
        this._cancel = null;
        if (this._service) {
            if (this._incoming)
                this._service.disconnect(this._incoming);
            this._service.stop();
            this._service.close();
            this._service = null;
            this._incoming = 0;
        }
        for (const file of this._files) {
            try {
                file.delete(null);
            } catch (_) {
            }
        }
        this._files = [];
        this._pointerFile = null;
        this._textFile = null;
    }

    _getPosition() {
        const unavailable = [-2147483648, -2147483648, 0, 0];
        try {
            const views = global.stage.peek_stage_views();
            if (views.length !== 1)
                return unavailable;
            const view = views[0];
            if (view.get_transform() !== Mtk.MonitorTransform.NORMAL)
                return unavailable;
            const framebuffer = view.get_onscreen();
            if (!framebuffer)
                return unavailable;
            const width = framebuffer.get_width();
            const height = framebuffer.get_height();
            const scale = view.get_scale();
            const layout = view.layout;
            const [point] = global.backend.get_cursor_tracker().get_pointer();
            if (!(width > 0 && height > 0 && Number.isFinite(scale) && scale > 0) ||
                !Number.isFinite(point.x) || !Number.isFinite(point.y))
                return unavailable;
            const x = Math.trunc((point.x - layout.x) * scale);
            const y = Math.trunc((point.y - layout.y) * scale);
            return [Math.max(0, Math.min(width - 1, x)),
                Math.max(0, Math.min(height - 1, y)), width, height];
        } catch (_) {
            return unavailable;
        }
    }

    async _commit(connection) {
        const cancel = this._cancel;
        try {
            const input = connection.get_input_stream();
            const bytes = new Uint8Array(4);
            const data = new DataView(bytes.buffer);
            const reply = new Uint8Array(1);
            while (!cancel.is_cancelled()) {
                let offset = 0;
                while (offset < bytes.length) {
                    const chunk = await input.read_bytes_async(bytes.length - offset,
                        GLib.PRIORITY_DEFAULT_IDLE, cancel);
                    if (!chunk.get_size() || cancel.is_cancelled())
                        return;
                    bytes.set(chunk.get_data(), offset);
                    offset += chunk.get_size();
                }
                const scalar = data.getUint32(0, true);
                const ready = !Main.sessionMode.isLocked && !Main.sessionMode.isGreeter &&
                    Main.inputMethod && !Main.inputMethod.hasPreedit();
                reply[0] = ready && (!scalar || (Main.inputMethod.currentFocus &&
                    scalar <= 0x10ffff && (scalar < 0xd800 || scalar > 0xdfff))) ? 1 : 0;
                if (reply[0] && scalar) {
                    Main.inputMethod.commit(String.fromCodePoint(scalar));
                    await new Promise(resolve => GLib.idle_add(GLib.PRIORITY_DEFAULT_IDLE, () => {
                        resolve();
                        return GLib.SOURCE_REMOVE;
                    }));
                }
                connection.get_socket().send(reply, cancel);
            }
        } catch (_) {
        } finally {
            try {
                connection.close(null);
            } catch (_) {
            }
        }
    }

    _accept(connection, source) {
        try {
            if (!this._service)
                return true;
            const socket = connection.get_socket();
            const uid = socket.get_credentials().get_unix_user();
            if (uid !== 0 && uid !== this._uid)
                return true;
            if (source !== this._pointerFile) {
                if (uid === 0 && source === this._textFile) {
                    this._commit(connection);
                    connection = null;
                }
                return true;
            }
            const position = this._getPosition();
            const reply = new Uint8Array(16);
            const data = new DataView(reply.buffer);
            for (let i = 0; i < position.length; i++)
                data.setInt32(i * 4, position[i], true);
            socket.set_blocking(false);
            let offset = 0;
            while (offset < reply.length) {
                const written = socket.send(reply.subarray(offset), null);
                if (written <= 0)
                    break;
                offset += written;
            }
        } catch (_) {
        } finally {
            try {
                connection?.close(null);
            } catch (_) {
            }
        }
        return true;
    }
}
