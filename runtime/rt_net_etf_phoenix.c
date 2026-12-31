#include "rt_net_etf_internal.h"
#include <stdio.h>

extern V instar_sys_b64_encode(int n, V *args);

static bool etf_write_opt_instar_str(NetBuf *b, V opt) {
    if (opt.kind == V_UNIT || is_tag(opt, "None")) return etf_write_atom(b, "nil");
    if (is_tag(opt, "Some") && size(opt) == 1) {
        V s = at(opt, 0);
        if (s.kind == V_STRING) return etf_write_binary(b, str(s), (size_t)size(s));
    }
    if (opt.kind == V_STRING) return etf_write_binary(b, str(opt), (size_t)size(opt));
    return false;
}

static V encode_phoenix(int n, V *args, bool binary) {
    if (n < 5 || args[2].kind != V_STRING || args[3].kind != V_STRING) {
        return rt_err(vs("etf::encode_phoenix expects (join_ref, ref, topic, event, payload)"));
    }
    if (binary && args[4].kind != V_BYTES) {
        return rt_err(vs("etf::encode_phoenix_binary expects a Bytes payload"));
    }
    NetBuf out;
    nb_init_held(&out, RT_WIRE_MAX_FRAME_BYTES);
    char err[256] = {0};
    bool ok = nb_putc(&out, ETF_VERSION) &&
              nb_putc(&out, ETF_SMALL_TUPLE) && nb_putc(&out, 5) &&
              etf_write_opt_instar_str(&out, args[0]) &&
              etf_write_opt_instar_str(&out, args[1]) &&
              etf_write_binary(&out, str(args[2]), (size_t)size(args[2])) &&
              etf_write_binary(&out, str(args[3]), (size_t)size(args[3]));
    if (ok) {
        V payload = args[4];
        ok = binary ? etf_write_binary(&out, (const char *)v_bytes_ptr(payload), v_bytes_len(payload))
                    : etf_encode_json_val(payload, &out, 0, err, sizeof(err));
    }
    if (!ok) {
        if (!err[0]) snprintf(err, sizeof(err), out.oom ? "Phoenix ETF frame exceeds 16 MiB" : "Phoenix ETF encode failed");
        rt_release();
        return rt_err(vs(err));
    }
    V b = v_bytes(out.data, out.len);
    rt_release();
    return rt_ok(b);
}

V instar_etf_encode_phoenix(int n, V *args) {
    return encode_phoenix(n, args, false);
}

V instar_etf_encode_phoenix_binary(int n, V *args) {
    return encode_phoenix(n, args, true);
}

static bool phoenix_payload_to_json(EtfIn *r, NetBuf *out) {
    if (r->off >= r->len) return ei_fail(r, "truncated ETF payload");
    uint8_t kind = r->bytes[r->off];
    if (kind == ETF_MAP) return ei_term_to_json(r, out, 0);
    if (kind != ETF_BINARY) return ei_fail(r, "expected map or binary payload in Phoenix ETF frame");

    const uint8_t *data = NULL;
    size_t len = 0;
    r->off++;
    if (!ei_binary(r, &data, &len)) return false;
    V args[] = {v_bytes(data, len), vb(false)};
    LmFrame frame = {lm_top, args, 2};
    lm_top = &frame;
    V b64 = instar_sys_b64_encode(2, args);
    bool ok = nb_putc(out, '"') && nb_append(out, str(b64), (size_t)size(b64)) && nb_putc(out, '"');
    lm_top = frame.prev;
    return ok;
}

V instar_etf_decode_phoenix(int n, V *args) {
    if (n < 1 || args[0].kind != V_BYTES) return rt_err(vs("etf::decode_phoenix expects Bytes"));
    const uint8_t *p = v_bytes_ptr(args[0]);
    size_t len = v_bytes_len(args[0]);
    if (len == 0 || len > RT_WIRE_MAX_FRAME_BYTES) {
        return rt_err(vs("Phoenix ETF payload empty or exceeds 16 MiB"));
    }
    EtfIn r = {.bytes = p, .len = len, .off = 0};
    uint8_t ver = 0, ftag = 0;
    if (!ei_u8(&r, &ver) || ver != ETF_VERSION) return rt_err(vs("invalid ETF version byte"));
    if (!ei_u8(&r, &ftag)) return rt_err(vs(r.err));
    bool is_list = false;
    uint32_t arity = 0;
    if (ftag == ETF_SMALL_TUPLE) {
        uint8_t a = 0;
        if (!ei_u8(&r, &a)) return rt_err(vs(r.err));
        arity = a;
    } else if (ftag == ETF_LARGE_TUPLE) {
        if (!ei_u32(&r, &arity)) return rt_err(vs(r.err));
    } else if (ftag == ETF_LIST) {
        if (!ei_u32(&r, &arity)) return rt_err(vs(r.err));
        is_list = true;
    } else {
        return rt_err(vs("expected 5-part Phoenix ETF frame"));
    }
    if (arity != 5) return rt_err(vs("Phoenix ETF frame must have 5 elements"));

    const uint8_t *jr_p = NULL, *rf_p = NULL, *tp_p = NULL, *ev_p = NULL;
    size_t jr_n = 0, rf_n = 0, tp_n = 0, ev_n = 0;
    bool jr_nil = false, rf_nil = false, dummy_nil = false;
    if (!ei_read_key_or_opt_str(&r, true, &jr_p, &jr_n, &jr_nil)) return rt_err(vs(r.err));
    if (!ei_read_key_or_opt_str(&r, true, &rf_p, &rf_n, &rf_nil)) return rt_err(vs(r.err));
    if (!ei_read_key_or_opt_str(&r, false, &tp_p, &tp_n, &dummy_nil)) return rt_err(vs(r.err));
    if (!ei_read_key_or_opt_str(&r, false, &ev_p, &ev_n, &dummy_nil)) return rt_err(vs(r.err));
    NetBuf jbuf;
    nb_init_held(&jbuf, RT_ETF_MAX_JSON_BYTES);
    bool ok = nb_puts(&jbuf, "{\"join_ref\":") &&
              (jr_nil ? nb_puts(&jbuf, "null") : nb_append_json_str(&jbuf, (const char *)jr_p, jr_n)) &&
              nb_puts(&jbuf, ",\"ref\":") &&
              (rf_nil ? nb_puts(&jbuf, "null") : nb_append_json_str(&jbuf, (const char *)rf_p, rf_n)) &&
              nb_puts(&jbuf, ",\"topic\":") &&
              nb_append_json_str(&jbuf, (const char *)tp_p, tp_n) &&
              nb_puts(&jbuf, ",\"event\":") &&
              nb_append_json_str(&jbuf, (const char *)ev_p, ev_n) &&
              nb_puts(&jbuf, ",\"payload\":") &&
              phoenix_payload_to_json(&r, &jbuf) &&
              nb_putc(&jbuf, '}');
    if (ok && is_list) {
        uint8_t tail = 0;
        if (!ei_u8(&r, &tail) || tail != ETF_NIL) {
            ei_fail(&r, "improper Phoenix ETF list");
            ok = false;
        }
    }
    if (!ok || r.off != r.len) {
        const char *msg = r.err[0] ? r.err : (jbuf.oom ? "Phoenix ETF JSON representation too large" : "trailing bytes after Phoenix ETF frame");
        rt_release();
        return rt_err(vs(msg));
    }
    V s = literal((const char *)jbuf.data, jbuf.len);
    rt_release();
    return lm_json_decode_bounded(s, RT_ETF_MAX_JSON_BYTES, "ETF JSON representation too large");
}
