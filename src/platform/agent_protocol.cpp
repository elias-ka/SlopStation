#include "agent_protocol.h"

#include <cstdio>

static bool agent_is_separator(char c) { return c == ' ' || c == '\t'; }

bool agent_parse_address(Str address, char* host, iz host_cap, u16* port) {
  if (!host || !port || host_cap <= 0) {
    return false;
  }
  Str host_part{};
  Str port_part = address;
  if (address.len > 0) {
    iz colon = -1;
    for (iz i = 0; i < address.len; i++) {
      if (address.data[i] == ':') {
        if (colon >= 0) {
          return false; // [ADDR:]PORT allows at most one colon
        }
        colon = i;
      }
    }
    if (colon >= 0) {
      host_part = str_take_head(address, colon);
      port_part = str_cut_head(address, colon + 1);
    }
  }
  u64 port_value = 0;
  if (address.len > 0) {
    if (port_part.len == 0) {
      return false;
    }
    for (iz i = 0; i < port_part.len; i++) {
      char c = port_part.data[i];
      if (c < '0' || c > '9') {
        return false;
      }
      port_value = port_value * 10u + (u32)(c - '0');
      if (port_value > 0xFFFFu) {
        return false;
      }
    }
  } else {
    port_value = AGENT_DEFAULT_PORT;
  }
  Str name =
      host_part.len > 0 ? host_part : str_from_cstr(AGENT_DEFAULT_HOST);
  if (name.len >= host_cap) {
    return false;
  }
  u32 ipv4 = 0;
  if (!os_parse_ipv4(name, &ipv4)) {
    return false;
  }
  mem_zero(host, host_cap);
  mem_copy(host, name.data, name.len);
  *port = (u16)port_value;
  return true;
}

u32 agent_tokenize(char* line, char* tokens[], u32 capacity) {
  u32 count = 0;
  char* p = line;
  while (*p && count < capacity) {
    while (agent_is_separator(*p)) {
      p++;
    }
    if (!*p) {
      break;
    }
    char* token = p;
    if (*p == '"') {
      token = ++p;
      char* out = p;
      while (*p) {
        if (*p == '"') {
          if (p[1] == '"') {
            *out++ = '"';
            p += 2;
            continue;
          }
          break;
        }
        *out++ = *p++;
      }
      if (*p == '"') {
        p++;
      }
      *out = 0;
    } else {
      while (*p && !agent_is_separator(*p)) {
        p++;
      }
      if (*p) {
        *p++ = 0;
      }
    }
    tokens[count++] = token;
  }
  return count;
}

iz agent_ok_json(char* out, iz cap) {
  return (iz)std::snprintf(out, (size_t)cap, "{\"ok\":true,\"proto\":1}");
}

iz agent_error_json(char* out, iz cap, char const* code, char const* message,
                    char const* hint) {
  return (iz)std::snprintf(
      out, (size_t)cap,
      "{\"ok\":false,\"proto\":1,\"error\":{\"code\":\"%s\","
      "\"message\":\"%s\",\"hint\":\"%s\"}}",
      code, message, hint ? hint : "");
}

iz agent_help_json(char* out, iz cap) {
  iz at = (iz)std::snprintf(out, (size_t)cap,
                            "{\"ok\":true,\"proto\":1,\"commands\":[");
  u32 command_count = (u32)countof(AGENT_COMMAND_HELP);
  for (u32 i = 0; i < command_count && at > 0 && (size_t)at < (size_t)cap;
       i++) {
    at += (iz)std::snprintf(
        out + at, (size_t)(cap - at),
        "%s{\"name\":\"%s\",\"usage\":\"%s\",\"example\":\"%s\"}", i ? "," : "",
        AGENT_COMMAND_HELP[i].name, AGENT_COMMAND_HELP[i].usage,
        AGENT_COMMAND_HELP[i].example);
  }
  if (at > 0 && (size_t)at < (size_t)cap) {
    at += (iz)std::snprintf(out + at, (size_t)(cap - at), "]}");
  }
  return at;
}

iz agent_schema_json(char* out, iz cap) {
  return (iz)std::snprintf(
      out, (size_t)cap,
      "{\"ok\":true,\"proto\":1,\"schema\":{"
      "\"protocol\":1,"
      "\"request\":\"one line: COMMAND [ARG...]\","
      "\"response\":\"one JSON object per line\","
      "\"success\":\"{ok:true,proto:1,...}\","
      "\"error\":\"{ok:false,proto:1,error:{code,message,hint}}\","
      "\"stop\":\"{ok:true,proto:1,stop:{reason,pc,cycles_run,frames,"
      "breakpoint?}}\","
      "\"state\":\"{ok,proto,halted,pc,cycles,frame,scanline,gpu_status,irq:{"
      "stat,mask}}\","
      "\"regs\":\"{ok,proto,pc,regs:{abi,rN},gpr:[32],cop0:{sr,badvaddr,cause,"
      "epc,prid},gte?}\","
      "\"fields\":\"{ok,proto,path,fields:[{path,offset,size,count,category,"
      "kind,value,decoded?}]"
      "}\","
      "\"read\":\"{ok,proto,addr,len,data|file,warning?}\","
      "\"breakpoints\":\"{ok,proto,breakpoints:[{id,addr,hits,enabled}]}\","
      "\"snapshots\":\"{ok,proto,snapshots:[{name,slot}]}\","
      "\"diff\":\"{ok,proto,diff:[{path,offset,size,before,after}]}\","
      "\"vram\":\"{ok,proto,vram:{hash,bytes}|{path,bytes}|{rect:{x,y,w,h,"
      "pixels}}}\","
      "\"screenshot\":\"{ok,proto,screenshot:{path,width,height}}\","
      "\"trace\":\"{ok,proto,last_pcs:[...],count,dropped}, "
      "{hits:[{pc,hits}]}, or "
      "{device_trace:[{pc,cycles,region,offset,write,value}],count,dropped}\","
      "\"stop_reasons\":[\"breakpoint\",\"step\",\"cycle_limit\",\"frame_"
      "limit\","
      "\"timeout\",\"interrupt\",\"detached\",\"error\"],"
      "\"error_codes\":[\"bad_request\",\"bad_hex\",\"running\",\"read_too_"
      "large\","
      "\"address_unmapped\",\"write_failed\",\"snapshot_limit\",\"snapshot_"
      "failed\","
      "\"snapshot_missing\",\"snapshot_mismatch\",\"breakpoint_limit\","
      "\"breakpoint_missing\",\"too_many\",\"screenshot_failed\",\"vram_"
      "failed\","
      "\"rect_too_large\",\"file_error\",\"unknown_command\",\"path_not_"
      "found\","
      "\"response_too_large\"],"
      "\"limits\":{\"inline_read\":%u,\"file_read\":%u,"
      "\"disas\":%u,\"vram_rect\":%u,\"trace\":%u}"
      "}}",
      AGENT_INLINE_READ_MAX, AGENT_FILE_READ_MAX, AGENT_DISAS_MAX,
      AGENT_VRAM_RECT_MAX_PIXELS, AGENT_TRACE_RING);
}

// Returns the replacement byte for a single-character JSON escape, or 0 when
// the byte needs the general control-character path.
static char agent_json_short_escape(unsigned char c) {
  switch (c) {
  case '"':
  case '\\':
    return (char)c;
  case '\n':
    return 'n';
  case '\r':
    return 'r';
  case '\t':
    return 't';
  default:
    return 0;
  }
}

iz agent_json_string(char* out, iz cap, char const* value) {
  iz at = 0;
  if (cap <= 0) {
    return 0;
  }
  if (at < cap - 1) {
    out[at++] = '"';
  }
  for (char const* p = value; p && *p && at < cap - 2; p++) {
    unsigned char c = (unsigned char)*p;
    char escape = agent_json_short_escape(c);
    if (escape != 0) {
      out[at++] = '\\';
      if (at < cap - 1) {
        out[at++] = escape;
      }
    } else if (c < 0x20) {
      if (at + 6 < cap) {
        std::snprintf(out + at, (size_t)(cap - at), "\\u%04X", c);
        at += 6;
      }
    } else {
      out[at++] = (char)c;
    }
  }
  if (at < cap - 1) {
    out[at++] = '"';
  }
  out[at] = 0;
  return at;
}
