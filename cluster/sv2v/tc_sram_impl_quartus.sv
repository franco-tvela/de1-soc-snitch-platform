// Quartus-side tc_sram_impl for the sv2v flow.
//
// Same parameter and port contract as upstream's tc_sram_impl: each
// single-port SRAM maps to a fixed-geometry cyclone_sram_<words>x<width>
// (an M10K altsyncram, defined in rtl/cyclone_sram_primitive.sv).
module tc_sram_impl #(
  parameter int unsigned NumWords    = 32'd1024,
  parameter int unsigned DataWidth   = 32'd128,
  parameter int unsigned ByteWidth   = 32'd8,
  parameter int unsigned NumPorts    = 32'd1,
  parameter int unsigned Latency     = 32'd1,
  parameter              SimInit     = "none",
  parameter bit          PrintSimCfg = 1'b0,
  parameter              ImplKey     = "none",
  parameter type         impl_in_t   = logic,
  parameter type         impl_out_t  = logic,
  parameter impl_out_t   ImplOutSim  = '0,
  parameter int unsigned AddrWidth   = (NumWords > 1) ? $clog2(NumWords) : 1,
  parameter int unsigned BeWidth     = (DataWidth + ByteWidth - 1) / ByteWidth,
  parameter type         addr_t      = logic [AddrWidth-1:0],
  parameter type         data_t      = logic [DataWidth-1:0],
  parameter type         be_t        = logic [BeWidth-1:0]
) (
  input  logic                 clk_i,
  input  logic                 rst_ni,
  input  impl_in_t             impl_i,
  output impl_out_t            impl_o,
  input  logic  [NumPorts-1:0] req_i,
  input  logic  [NumPorts-1:0] we_i,
  input  addr_t [NumPorts-1:0] addr_i,
  input  data_t [NumPorts-1:0] wdata_i,
  input  be_t   [NumPorts-1:0] be_i,
  output data_t [NumPorts-1:0] rdata_o
);
  // Only the single-port, latency-1 SRAMs Snitch generates are supported.
  if (NumPorts != 1 || Latency != 1) begin : gen_unsupported
    $error("tc_sram_impl (Quartus): only NumPorts=1, Latency=1 is supported");
  end

  assign impl_o = '0;

  // One fixed-geometry module per SRAM shape, as defined in the board
  // repository's rtl/cyclone_sram_primitive.sv. Fixed port widths keep the
  // Yosys black box exact (a parameterized black box would take its port
  // widths from the defaults).
  if (NumWords == 512 && DataWidth == 64) begin : gen_512x64
    cyclone_sram_512x64 i_mem (
      .clk_i, .req_i (req_i[0]), .we_i (we_i[0]), .addr_i (addr_i[0]),
      .wdata_i (wdata_i[0]), .be_i (be_i[0]), .rdata_o (rdata_o[0]));
  end else if (NumWords == 128 && DataWidth == 128) begin : gen_128x128
    cyclone_sram_128x128 i_mem (
      .clk_i, .req_i (req_i[0]), .we_i (we_i[0]), .addr_i (addr_i[0]),
      .wdata_i (wdata_i[0]), .be_i (be_i[0]), .rdata_o (rdata_o[0]));
  end else if (NumWords == 128 && DataWidth == 24) begin : gen_128x24
    cyclone_sram_128x24 i_mem (
      .clk_i, .req_i (req_i[0]), .we_i (we_i[0]), .addr_i (addr_i[0]),
      .wdata_i (wdata_i[0]), .be_i (be_i[0]), .rdata_o (rdata_o[0]));
  end else begin : gen_unknown_geometry
    $error("tc_sram_impl (Quartus): no cyclone_sram module for this geometry");
  end
endmodule
