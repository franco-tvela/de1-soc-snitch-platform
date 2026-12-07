// Snitch register file for Cyclone V LUT RAM (MLAB), replacing upstream's
// snitch_regfile_ff.sv. Same ports and the same behaviour: writes take effect
// at the clock edge, reads are combinational, nothing is reset.
//
// The flip-flop version costs 32 x 32 registers plus a 32-to-1 multiplexer
// per bit and read port. Here the registers are a RAM array that Quartus
// places in MLABs, which have one write port and asynchronous reads. Quartus
// infers at most two read ports per array, so the array is kept in
// ceil(NR_READ_PORTS / 2) identical copies, all written together: one copy
// for the integer register file (2 reads), two for the FP one (3 reads).
//
// ZERO_REG_ZERO: x0 reads as zero. The flip-flop version clears mem[0] on
// every clock instead; seen from the ports it is the same.
//
// yosys_generic.ys keeps these arrays as memories, gives each a plain name
// and checks there are exactly six (two cores x 1 integer + 2 FP copies).
module snitch_regfile #(
  parameter int unsigned DATA_WIDTH     = 32,
  parameter int unsigned NR_READ_PORTS  = 2,
  parameter int unsigned NR_WRITE_PORTS = 1,
  parameter bit          ZERO_REG_ZERO  = 0,
  parameter int unsigned ADDR_WIDTH     = 4
) (
  input  logic                                      clk_i,
  input  logic [NR_READ_PORTS-1:0][ADDR_WIDTH-1:0]  raddr_i,
  output logic [NR_READ_PORTS-1:0][DATA_WIDTH-1:0]  rdata_o,
  input  logic [NR_WRITE_PORTS-1:0][ADDR_WIDTH-1:0] waddr_i,
  input  logic [NR_WRITE_PORTS-1:0][DATA_WIDTH-1:0] wdata_i,
  input  logic [NR_WRITE_PORTS-1:0]                 we_i
);
  // Both users in Snitch have one write port. More would need the
  // live-value-table scheme of upstream's snitch_regfile_fpga.sv.
  if (NR_WRITE_PORTS != 1) begin : gen_unsupported
    $error("snitch_regfile_mlab: exactly one write port is supported");
  end

  localparam int unsigned NumWords  = 2**ADDR_WIDTH;
  localparam int unsigned NumCopies = (NR_READ_PORTS + 1) / 2;

  for (genvar c = 0; c < NumCopies; c++) begin : gen_copy
    logic [DATA_WIDTH-1:0] mem [NumWords];

    always_ff @(posedge clk_i) begin
      if (we_i[0]) mem[waddr_i[0]] <= wdata_i[0];
    end

    for (genvar i = 2 * c; i < 2 * c + 2 && i < NR_READ_PORTS; i++) begin : gen_read_port
      assign rdata_o[i] = (ZERO_REG_ZERO && raddr_i[i] == '0) ? '0 : mem[raddr_i[i]];
    end
  end
endmodule
