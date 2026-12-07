// Yosys-side black boxes for the fixed-geometry SRAMs defined in
// rtl/cyclone_sram_primitive.sv. Port widths must match that file exactly.
(* blackbox *) module cyclone_sram_512x64 (input clk_i, req_i, we_i,
  input [8:0] addr_i, input [63:0] wdata_i, input [7:0] be_i, output [63:0] rdata_o);
endmodule
(* blackbox *) module cyclone_sram_128x128 (input clk_i, req_i, we_i,
  input [6:0] addr_i, input [127:0] wdata_i, input [15:0] be_i, output [127:0] rdata_o);
endmodule
(* blackbox *) module cyclone_sram_128x24 (input clk_i, req_i, we_i,
  input [6:0] addr_i, input [23:0] wdata_i, input [2:0] be_i, output [23:0] rdata_o);
endmodule
