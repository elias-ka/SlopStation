#include "agent_protocol.h"

#include <cstdio>

static bool agent_is_separator(char c) { return c == ' ' || c == '\t'; }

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
  struct CommandHelp {
    char const* name;
    char const* usage;
    char const* example;
  };
  static constexpr CommandHelp COMMANDS[] = {
      {"state", "state [--subsystem PATH]", "state --subsystem gpu"},
      {"regs", "regs [--full]", "regs --full"},
      {"read", "read ADDR [LEN] [--file PATH]", "read 0x80010000 64"},
      {"write", "write ADDR HEXBYTES", "write 0x80010000 00000000"},
      {"fields", "fields PATH [--depth N] [--limit N] [--category C]",
       "fields spu.voice[3] --depth 2"},
      {"step", "step [COUNT]", "step 1"},
      {"run", "run [--max-cycles N] [--max-frames N] [--timeout-ms N]",
       "run --max-cycles 1000000 --timeout-ms 2000"},
      {"run-to",
       "run-to ADDR [--max-cycles N] [--max-frames N] [--timeout-ms N]",
       "run-to 0x80011C18 --max-cycles 1000000"},
      {"bp", "bp add ADDR | bp del ID | bp list", "bp add 0x80011C18"},
      {"snapshot", "snapshot save NAME | snapshot list | snapshot drop NAME",
       "snapshot save before"},
      {"diff", "diff BEFORE AFTER", "diff before after"},
      {"gpu", "gpu", "gpu"},
      {"timers", "timers", "timers"},
      {"dma", "dma", "dma"},
      {"irq", "irq", "irq"},
      {"spu", "spu", "spu"},
      {"cd", "cd", "cd"},
      {"cdrom", "cdrom", "cdrom"},
      {"mdec", "mdec", "mdec"},
      {"sio0", "sio0", "sio0"},
      {"pad", "pad", "pad"},
      {"memcard", "memcard", "memcard"},
      {"disc", "disc", "disc"},
      {"bus", "bus", "bus"},
      {"cache", "cache", "cache"},
      {"cpu", "cpu", "cpu"},
      {"gte", "gte", "gte"},
      {"machine", "machine", "machine"},
      {"disas", "disas [ADDR] [COUNT]", "disas 0x80011BF8 8"},
      {"vram", "vram hash | vram rect X Y W H | vram dump PATH",
       "vram rect 0 0 16 16"},
      {"screenshot", "screenshot --file PATH", "screenshot --file shot.png"},
      {"trace",
       "trace last-pcs N | trace hits [ADDR...] | trace device [--region NAME] "
       "[--limit N]",
       "trace device --region gpu"},
      {"help", "help", "help"},
      {"schema", "schema", "schema"},
      {"detach", "detach", "detach"},
  };
  iz at = (iz)std::snprintf(out, (size_t)cap,
                            "{\"ok\":true,\"proto\":1,\"commands\":[");
  u32 command_count = (u32)countof(COMMANDS);
  for (u32 i = 0; i < command_count && at > 0 && (size_t)at < (size_t)cap;
       i++) {
    at += (iz)std::snprintf(
        out + at, (size_t)(cap - at),
        "%s{\"name\":\"%s\",\"usage\":\"%s\",\"example\":\"%s\"}", i ? "," : "",
        COMMANDS[i].name, COMMANDS[i].usage, COMMANDS[i].example);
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
      "\"limits\":{\"inline_read\":4096,\"file_read\":1048576,"
      "\"disas\":64,\"vram_rect\":4096,\"trace\":256}"
      "}}");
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
