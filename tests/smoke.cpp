#include <iostream>
#include "kvstore/cmd_page.hpp"
#include "kvstore/l2p.hpp"
#include <cassert>
int main()
{
    kvse::DramPage p{};
    p.pkt_sum = 0;
    p.page_crc = kvse::page_crc32(p);
    assert(sizeof(p) == 4096);
    kvse::SegmentList s;
    assert(kvse::dram_cmd_type::dram_cmd_unuse == 0);
    assert(kvse::dram_cmd_type::dram_cmd_read  == 1);
    assert(kvse::dram_cmd_type::dram_cmd_write == 2);
    assert(kvse::dram_cmd_type::dram_cmd_end   == 3);

    kvse::DramPacket pkt{};
    pkt.pkt_type = kvse::dram_cmd_type::dram_cmd_write;
    pkt.rsp_stu = kvse::dram_rsp_stu::dram_rsp_unuse;
    pkt.dram_lba = 100;
    pkt.nand_lba = 200;
    pkt.lba_size = 16;

    assert(pkt.pkt_type == 2);
    assert(kvse::encode_dram_cmd(kvse::MoveDirection::Offload) == 2);
    assert(kvse::encode_dram_cmd(kvse::MoveDirection::Load) == 1);

    std::cout << "Finished" << std::endl;


    return 0;
}