#include "dns.h"
#include "../processes/process.h"
#include "../tables/syscalls.h"
#include "../io/log.h"
#include "networking.h"
#include "../utilities/random.h"
#include "ip.h"
#include <shared/network_defines.h>
#include "userspace_api/socket.h"

static int dns_skip_name(const uint8_t* buf, size_t len, size_t off)
{
    size_t start = off;

    while (off < len) {
        uint8_t b = buf[off];

        if (b == 0) {
            /* root label: end of name */
            return (int)(off + 1);
        }

        if ((b & 0xC0) == 0xC0) {
            /* compression pointer: 2 bytes, and it terminates the name */
            if (off + 2 > len) return -1;
            return (int)(off + 2);
        }

        if (b & 0xC0) {
            return -1;
        }

        if (off + 1 + (size_t)b > len) return -1;
        off += 1 + (size_t)b;

        if (off - start > DNS_MAX_DOMAIN_NAME_LEN) return -1;
    }

    return -1;
}

static int dns_name_encode(const unsigned char* name, uint8_t* out, uint64_t cap)
{
    uint64_t o = 0;
    while (*name) {
        uint64_t n = 0;
        while (name[n] && name[n] != '.') n++;
        if (n == 0 || n > DNS_MAX_LABEL_LEN) return -1;
        if (o + 1 + n + 1 > cap) return -1;
        out[o++] = (uint8_t)n;
        memcpy(out + o, name, n);
        o += n;
        name += n;
        if (*name == '.') name++;
    }
    if (o + 1 > cap) return -1;
    out[o++] = 0;
    if (o > DNS_MAX_DOMAIN_NAME_LEN) return -1;
    return (int)o;
}

static dns_ret_code_e dns_write_query(uint8_t* data, uint64_t cap, uint16_t xid,
                                      uint16_t flags, const unsigned char* domain_name,
                                      uint64_t* out_len)
{
    if (!data || !domain_name || !out_len) return DNS_RET_FAILURE;
    if (cap < sizeof(dns_header_t) + sizeof(dns_question_tail_t)) return DNS_RET_FAILURE;

    dns_header_t* hdr = (dns_header_t*)data;
    hdr->xid         = switch_endian16(xid);
    hdr->flags       = switch_endian16(flags);
    hdr->n_questions = switch_endian16(1);
    hdr->n_answers   = 0;
    hdr->n_auth_rrs  = 0;
    hdr->n_add_rrs   = 0;

    uint64_t name_cap = cap - sizeof(dns_header_t) - sizeof(dns_question_tail_t);
    int n = dns_name_encode(domain_name, data + sizeof(dns_header_t), name_cap);
    if (n < 0) return DNS_RET_FAILURE;

    dns_question_tail_t* tail = (dns_question_tail_t*)(data + sizeof(dns_header_t) + n);
    tail->qtype  = switch_endian16(DNS_TYPE_A);
    tail->qclass = switch_endian16(DNS_CLASS_IN);

    *out_len = sizeof(dns_header_t) + (uint64_t)n + sizeof(dns_question_tail_t);
    return DNS_RET_SUCCESS;
}

uint32_t dns_lookup(const unsigned char* domain_name){
    /* TODO: allow for CNAME resolution*/
    if (!domain_name) return 0;

    process_t* curr_proc = get_current_process();
    if (!curr_proc) return 0;

    uint64_t emph_sock = ephemeral_ipv4_socket(curr_proc,SOCKET_TYPE_DGRAM,IP_PROTOCOL_UDP);
    if (!emph_sock) {
        error("[dns_lookup] Allocating emphemeral socket failed");
        return 0;
    }

    route_t* default_route = route_lookup(IP_BROADCAST_ADDRESS);
    if (!default_route){
        error("[dns_lookup] No route found for default interface via broadcast address");
        sys_close(curr_proc,emph_sock);
        return 0;
    }

    net_interface_t* default_iface = default_route->iface;
    if (!default_iface){
        error("[dns_lookup] Default route has no valid interface");
        sys_close(curr_proc,emph_sock);
        return 0;
    }

    if (!default_iface->dns_server_ip) {
        error("[dns_lookup] Default interface has no DNS server IP address");
        sys_close(curr_proc,emph_sock);
        return 0;
    }

    uint8_t dns_buf[512] = {0};
    uint64_t len = 0;
    uint16_t xid = (uint16_t)(simple_rand_u32() & 0xffff);

    if (dns_write_query(dns_buf, 
                        sizeof(dns_buf),
                        xid,
                        DNS_FLAG_OPCODE_QUERY | DNS_FLAG_QR_QUERY | DNS_FLAG_RD,
                        domain_name, &len) != DNS_RET_SUCCESS)
    {
        error("[dns_lookup] Failed to write dns query for lookup");
        sys_close(curr_proc,emph_sock);
        return 0;
    }

    in_sockaddr_t dest;
    dest.inet_addr = default_iface->dns_server_ip;
    dest.inet_port = DNS_UDP_PORT;
    dest.inet_family = INET_FAM_IPv4;

    uint64_t ret_bytes = sys_sendto(curr_proc,emph_sock,dns_buf,len,0,(sockaddr_t*)&dest,sizeof(dest));
    if (ret_bytes == (uint64_t)SYSCALL_FAIL){
        errorf("[dns_lookup] sys_sendto failed with return code: %d",ret_bytes);
        sys_close(curr_proc,emph_sock);
        return 0;
    }

    memset(dns_buf,0x0,sizeof(dns_buf));

    in_sockaddr_t sender;
    uint32_t sender_len = sizeof(sender);
    memset(&sender, 0x0,sender_len);

    ret_bytes = sys_recvfrom(curr_proc,emph_sock,dns_buf,sizeof(dns_buf),0, (sockaddr_t*)&sender ,&sender_len);
    sys_close(curr_proc,emph_sock);

    if (sender_len != sizeof(in_sockaddr_t) || sender.inet_port != DNS_UDP_PORT || sender.inet_addr != dest.inet_addr){
        warnf("[dns_lookup] Some idiot tried to spoof a DNS packet");
        return 0;
    }

    if (ret_bytes == (uint64_t)SYSCALL_FAIL){
        errorf("[dns_lookup] sys_recvfrom failed with return code: %d", ret_bytes);
        return 0;
    }

    if (ret_bytes < sizeof(dns_header_t)){
        errorf("[dns_lookup] sys_recvfrom returned too few bytes, expected >= %d, got: %d",sizeof(dns_header_t), ret_bytes);
        return 0;
    }

    dns_header_t* hdr = (dns_header_t*)dns_buf;

    uint16_t n_questions = switch_endian16(hdr->n_questions);
    uint16_t n_answers   = switch_endian16(hdr->n_answers);

    if (switch_endian16(hdr->xid) != xid || !(switch_endian16(hdr->flags) & DNS_FLAG_QR_RESPONSE) || !n_answers)
        return 0;
    
    uint32_t off = sizeof(dns_header_t);

    for (uint32_t i = 0; i < n_questions; i++){
        if (off > ret_bytes) 
            break;

        off = dns_skip_name(dns_buf,ret_bytes, off);
        if (off == (uint32_t)-1) 
           break;

        off += sizeof(uint16_t) * 2; /* qtype and qclass */
    }

    for (uint32_t i = 0; i < n_answers; i++){
        if (off > ret_bytes) 
            break;

        off = dns_skip_name(dns_buf,ret_bytes, off);
        if (off == (uint32_t)-1) 
            break;

        if (off + sizeof(dns_rr_tail) > ret_bytes)
            break;
        
            
        dns_rr_tail* tail = (dns_rr_tail*)(&dns_buf[off]);

        uint16_t rdlen = switch_endian16(tail->rdlen);
        if (off + sizeof(dns_rr_tail) + rdlen > ret_bytes) break;

        if (switch_endian16(tail->atype)  == DNS_TYPE_A &&
            switch_endian16(tail->aclass) == DNS_CLASS_IN && 
            rdlen                         == sizeof(uint32_t)) {


            /* To not have some alignmend fuckups*/
            uint32_t raw;
            memcpy(&raw, tail->rdata, sizeof(raw));
            uint32_t ip_addr = switch_endian32(raw);

            uint8_t dbg_buf[16];
            ipv4_to_str(ip_addr,dbg_buf);
            logf("DNS resolved: %s -> %s (ttl: %ds)",domain_name,dbg_buf, switch_endian32(tail->ttl));
            return ip_addr;

        }

        off += sizeof(dns_rr_tail) + rdlen;

    }
    
    return 0;
}
