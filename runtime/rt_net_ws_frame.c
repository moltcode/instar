#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_csprng.h"
#include "rt_net_internal.h"
#include "../utf8.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct WsRecvJob {
    RtNetOp op;
    NetBuf message;
    bool consumed_header;
    uint8_t opcode;
    uint8_t *payload;
    size_t len;
    bool closed;
    bool timed_out;
    bool ok;
    char err[256];
} WsRecvJob;

static void ws_recv_cleanup(void *ud) {
    WsRecvJob *j = (WsRecvJob *)ud;
    if (!j) return;
    if (j->op.locked && j->consumed_header) j->op.slot->read_state = RT_NET_READ_FAILED;
    net_op_release(&j->op);
    nb_free(&j->message);
    free(j->payload);
    free(j);
}

static void ws_recv_run(WsRecvJob *j, int64_t deadline) {
    RtNetSlot *s = j->op.slot;
    bool require_mask = !s->is_client_ws; // RFC 6455: client->server MUST be masked; server->client unmasked.

    nb_init(&j->message, RT_WIRE_MAX_FRAME_BYTES);
    uint8_t msg_opcode = 0;
    bool in_frag = false;

    if (s->read_state == RT_NET_READ_FAILED) snprintf(j->err, sizeof(j->err), RT_NET_ERR_READ_FAILED);
    if (s->read_state == RT_NET_READ_CLOSED) j->closed = j->ok = true;
    while (s->read_state == RT_NET_READ_OPEN) {
        uint8_t hdr[2];
        int r = net_read_exact(s, hdr, 2, deadline, !in_frag);
        if (r == 0) {
            j->closed = true;
            j->ok = true;
            break;
        }
        if (r == -2) {
            if (!in_frag) { j->timed_out = true; j->ok = true; }
            else snprintf(j->err, sizeof(j->err), "timeout mid-WebSocket frame");
            break;
        }
        if (r < 0) {
            j->closed = true;
            j->ok = true;
            break;
        }

        j->consumed_header = true;
        bool fin = (hdr[0] & 0x80) != 0;
        uint8_t rsv = hdr[0] & 0x70;
        uint8_t op = hdr[0] & 0x0F;
        bool masked = (hdr[1] & 0x80) != 0;
        uint64_t plen = hdr[1] & 0x7F;

        if (rsv != 0) {
            snprintf(j->err, sizeof(j->err), "WebSocket non-zero RSV bits");
            break;
        }
        if (require_mask && !masked) {
            snprintf(j->err, sizeof(j->err), "unmasked client WebSocket frame");
            break;
        }
        if (!require_mask && masked) {
            snprintf(j->err, sizeof(j->err), "masked server WebSocket frame");
            break;
        }

        if (plen == 126) {
            uint8_t ext[2];
            if (net_read_exact(s, ext, 2, deadline, false) != 1) {
                snprintf(j->err, sizeof(j->err), "truncated WebSocket length");
                break;
            }
            plen = ((uint64_t)ext[0] << 8) | ext[1];
            if (plen < 126) {
                snprintf(j->err, sizeof(j->err), "WebSocket length is not in its shortest form");
                break;
            }
        } else if (plen == 127) {
            uint8_t ext[8];
            if (net_read_exact(s, ext, 8, deadline, false) != 1) {
                snprintf(j->err, sizeof(j->err), "truncated WebSocket length");
                break;
            }
            plen = 0;
            for (int i = 0; i < 8; i++) plen = (plen << 8) | ext[i];
            if (plen <= 0xFFFF) {
                snprintf(j->err, sizeof(j->err), "WebSocket length is not in its shortest form");
                break;
            }
        }
        if (plen > RT_WIRE_MAX_FRAME_BYTES) {
            snprintf(j->err, sizeof(j->err), "WebSocket frame exceeds 16 MiB");
            break;
        }

        uint8_t mask[4] = {0, 0, 0, 0};
        if (masked && net_read_exact(s, mask, 4, deadline, false) != 1) {
            snprintf(j->err, sizeof(j->err), "truncated WebSocket mask");
            break;
        }

        bool is_control = (op >= 0x8);
        if (is_control) {
            if (!fin || plen > 125) {
                snprintf(j->err, sizeof(j->err), "invalid WebSocket control frame");
                break;
            }
            uint8_t cbuf[128];
            if (plen > 0 && net_read_exact(s, cbuf, (size_t)plen, deadline, false) != 1) {
                snprintf(j->err, sizeof(j->err), "truncated WebSocket control payload");
                break;
            }
            if (masked) {
                for (size_t i = 0; i < (size_t)plen; i++) cbuf[i] ^= mask[i & 3];
            }
            if (op == 0x8) {
                s->read_state = RT_NET_READ_CLOSED; // nothing after a close frame counts
                j->closed = true;
                j->ok = true;
                break;
            }
            if (op == 0x9 || op == 0xA) {
                if (!in_frag) {
                    j->opcode = op;
                    j->len = (size_t)plen;
                    if (plen > 0) {
                        j->payload = (uint8_t *)malloc((size_t)plen);
                        if (!j->payload) { snprintf(j->err, sizeof(j->err), "out of memory"); break; }
                        memcpy(j->payload, cbuf, (size_t)plen);
                    }
                    j->ok = true;
                    break;
                }
                // Interleaved ping/pong mid-fragment: continue reassembling data message.
                continue;
            }
            snprintf(j->err, sizeof(j->err), "unknown WebSocket control opcode");
            break;
        }

        if (!in_frag) {
            if (op != 0x1 && op != 0x2) {
                snprintf(j->err, sizeof(j->err), "unexpected WebSocket opcode %u", (unsigned)op);
                break;
            }
            msg_opcode = op;
        } else if (op != 0x0) {
            snprintf(j->err, sizeof(j->err), "expected continuation frame");
            break;
        }

        if (j->message.len + (size_t)plen > RT_WIRE_MAX_FRAME_BYTES) {
            snprintf(j->err, sizeof(j->err), "reassembled WebSocket message exceeds 16 MiB");
            break;
        }
        size_t old_len = j->message.len;
        if (!nb_reserve(&j->message, (size_t)plen)) {
            snprintf(j->err, sizeof(j->err), "out of memory");
            break;
        }
        if (plen > 0 && net_read_exact(s, j->message.data + old_len, (size_t)plen, deadline, false) != 1) {
            snprintf(j->err, sizeof(j->err), "truncated WebSocket payload");
            break;
        }
        if (masked) {
            for (size_t i = 0; i < (size_t)plen; i++) j->message.data[old_len + i] ^= mask[i & 3];
        }
        j->message.len += (size_t)plen;
        if (j->message.data) j->message.data[j->message.len] = '\0';

        if (fin) {
            j->opcode = msg_opcode;
            j->payload = j->message.data;
            j->len = j->message.len;
            j->message.data = NULL;
            j->ok = true;
            break;
        }
        in_frag = true;
    }
    if (!j->ok) s->read_state = RT_NET_READ_FAILED;
}

static V ws_send_frame_impl(int64_t handle, uint8_t opcode, const uint8_t *payload, size_t len) {
    if (len > RT_WIRE_MAX_FRAME_BYTES) return rt_err(vs("WebSocket frame exceeds 16 MiB"));
    if (opcode >= 0x8 && len > 125) return rt_err(vs("WebSocket control frame exceeds 125 bytes"));
    RtNetSlot *s = net_acquire(handle);
    if (!s) return rt_err(vs("invalid or closed WebSocket handle"));
    bool do_mask = s->is_client_ws;

    uint8_t hdr[14];
    size_t hlen = 0;
    hdr[hlen++] = (uint8_t)(0x80 | (opcode & 0x0F));
    uint8_t mask_bit = do_mask ? 0x80 : 0x00;
    if (len < 126) {
        hdr[hlen++] = (uint8_t)(mask_bit | len);
    } else if (len <= 0xFFFF) {
        hdr[hlen++] = (uint8_t)(mask_bit | 126);
        hdr[hlen++] = (uint8_t)((len >> 8) & 0xFF);
        hdr[hlen++] = (uint8_t)(len & 0xFF);
    } else {
        hdr[hlen++] = (uint8_t)(mask_bit | 127);
        uint64_t l64 = (uint64_t)len;
        for (int i = 7; i >= 0; i--) hdr[hlen++] = (uint8_t)((l64 >> (i * 8)) & 0xFF);
    }
    uint8_t mask[4] = {0, 0, 0, 0};
    if (do_mask) {
        if (!rt_csprng_fill(mask, sizeof(mask))) {
            net_release(s);
            return rt_err(vs("csprng unavailable"));
        }
        memcpy(hdr + hlen, mask, 4);
        hlen += 4;
    }

    NetWriteJob *job = (NetWriteJob *)calloc(1, sizeof(NetWriteJob));
    if (!job) { net_release(s); return rt_err(vs("out of memory")); }
    job->op.slot = s;
    job->len = hlen + len;
    job->data = (uint8_t *)malloc(job->len);
    if (!job->data) { net_write_cleanup(job); return rt_err(vs("out of memory")); }
    memcpy(job->data, hdr, hlen);
    if (len > 0) {
        memcpy(job->data + hlen, payload, len);
        if (do_mask) {
            for (size_t i = 0; i < len; i++) job->data[hlen + i] ^= mask[i & 3];
        }
    }

    net_write_run(job);
    V res = job->ok ? rt_ok(VUNIT) : rt_err(vs(job->err));
    rt_release();
    return res;
}

V instar_ws_recv(int n, V *args) {
    if (n < 2 || args[0].kind != V_INT || args[1].kind != V_INT) {
        return rt_err(vs("ws::recv expects (handle, timeout_ms)"));
    }
    RtNetSlot *s = net_acquire(args[0].i);
    if (!s) return rt_err(vs("invalid or closed WebSocket handle"));

    WsRecvJob *job = (WsRecvJob *)calloc(1, sizeof(WsRecvJob));
    if (!job) { net_release(s); return rt_err(vs("out of memory")); }
    job->op.slot = s;
    rt_hold(ws_recv_cleanup, job);
    int64_t deadline = net_make_deadline(args[1].i);
    int ready = rt_netpoll_lock(&job->op, RT_NET_READ, deadline);
    if (ready == 1) {
        ws_recv_run(job, deadline);
        rt_netpoll_unlock(&job->op);
    } else if (ready == 0) {
        job->timed_out = job->ok = true;
    } else {
        job->closed = job->ok = true;
    }
    V res;
    if (!job->ok) {
        res = rt_err(vs(job->err));
    } else if (job->closed) {
        res = rt_ok(tag("WsClosed", 0, NULL));
    } else if (job->timed_out) {
        res = rt_ok(tag("WsTimeout", 0, NULL));
    } else if (job->opcode == 0x1 && !instar_valid_utf8(job->payload, job->len)) {
        res = rt_err(vs("invalid UTF-8 in WebSocket text"));
    } else if (job->opcode == 0x1) {
        V txt = literal(job->payload ? (const char *)job->payload : "", job->len);
        res = rt_ok(tag("WsText", 1, &txt));
    } else if (job->opcode == 0x2) {
        V b = v_bytes(job->payload, job->len);
        res = rt_ok(tag("WsBinary", 1, &b));
    } else if (job->opcode == 0x9) {
        V b = v_bytes(job->payload, job->len);
        res = rt_ok(tag("WsPing", 1, &b));
    } else {
        V b = v_bytes(job->payload, job->len);
        res = rt_ok(tag("WsPong", 1, &b));
    }
    rt_release();
    return res;
}

V instar_ws_send_text(int n, V *args) {
    if (n < 2 || args[0].kind != V_INT || args[1].kind != V_STRING) {
        return rt_err(vs("ws::send_text expects (handle, text)"));
    }
    return ws_send_frame_impl(args[0].i, 0x1, (const uint8_t *)str(args[1]), (size_t)size(args[1]));
}

V instar_ws_send_binary(int n, V *args) {
    if (n < 2 || args[0].kind != V_INT || args[1].kind != V_BYTES) {
        return rt_err(vs("ws::send_binary expects (handle, bytes)"));
    }
    return ws_send_frame_impl(args[0].i, 0x2, v_bytes_ptr(args[1]), v_bytes_len(args[1]));
}

V instar_ws_send_pong(int n, V *args) {
    if (n < 2 || args[0].kind != V_INT || args[1].kind != V_BYTES) {
        return rt_err(vs("ws::send_pong expects (handle, bytes)"));
    }
    return ws_send_frame_impl(args[0].i, 0xA, v_bytes_ptr(args[1]), v_bytes_len(args[1]));
}

V instar_ws_send_close(int n, V *args) {
    if (n < 2 || args[0].kind != V_INT || args[1].kind != V_INT) {
        return rt_err(vs("ws::send_close expects (handle, code)"));
    }
    // RFC 6455 section 7.4: the others are unused or only ever reported locally.
    int64_t given = args[1].i;
    if (given < 1000 || given > 4999 || (given >= 1004 && given <= 1006) || given == 1015)
        return rt_err(vs("WebSocket close code can't be sent"));
    uint16_t code = (uint16_t)given;
    uint8_t buf[2] = {(uint8_t)(code >> 8), (uint8_t)(code & 0xFF)};
    return ws_send_frame_impl(args[0].i, 0x8, buf, 2);
}
