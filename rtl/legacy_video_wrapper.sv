module legacy_video_wrapper (
    input  wire         stream_clk,
    input  wire         stream_reset,
    input  wire         master_clk,
    input  wire         master_reset,

    input  wire [4:0]   control_address,
    input  wire         control_read,
    output wire [31:0]  control_readdata,
    input  wire         control_write,
    input  wire [31:0]  control_writedata,

    output wire [31:0]  master_address,
    output wire [5:0]   master_burstcount,
    output wire         master_read,
    input  wire [127:0] master_readdata,
    input  wire         master_readdatavalid,
    input  wire         master_waitrequest,

    input  wire         vid_clk,
    output wire [31:0]  vid_data,
    output wire         vid_underflow,
    output wire         vid_datavalid,
    output wire         vid_v_sync,
    output wire         vid_h_sync,
    output wire         vid_f,
    output wire         vid_h,
    output wire         vid_v
);
    wire [31:0] stream_data;
    wire        stream_valid;
    wire        stream_ready;
    wire        stream_startofpacket;
    wire        stream_endofpacket;

    alt_vipitc131_IS2Vid #(
        .NUMBER_OF_COLOUR_PLANES       (4),
        .COLOUR_PLANES_ARE_IN_PARALLEL (1),
        .BPS                           (8),
        .INTERLACED                    (0),
        .H_ACTIVE_PIXELS               (1024),
        .V_ACTIVE_LINES                (768),
        .ACCEPT_COLOURS_IN_SEQ         (0),
        .FIFO_DEPTH                    (1920),
        .CLOCKS_ARE_SAME               (0),
        .USE_CONTROL                   (0),
        .NO_OF_MODES                   (1),
        .THRESHOLD                     (1919),
        .STD_WIDTH                     (1),
        .GENERATE_SYNC                 (0),
        .USE_EMBEDDED_SYNCS            (0),
        .AP_LINE                       (0),
        .V_BLANK                       (0),
        .H_BLANK                       (0),
        .H_SYNC_LENGTH                 (136),
        .H_FRONT_PORCH                 (24),
        .H_BACK_PORCH                  (160),
        .V_SYNC_LENGTH                 (6),
        .V_FRONT_PORCH                 (3),
        .V_BACK_PORCH                  (29),
        .F_RISING_EDGE                 (0),
        .F_FALLING_EDGE                (0),
        .FIELD0_V_RISING_EDGE          (0),
        .FIELD0_V_BLANK                (0),
        .FIELD0_V_SYNC_LENGTH          (0),
        .FIELD0_V_FRONT_PORCH          (0),
        .FIELD0_V_BACK_PORCH           (0),
        .ANC_LINE                      (0),
        .FIELD0_ANC_LINE               (0)
    ) i_clocked_video_output (
        .is_clk        (stream_clk),
        .rst           (stream_reset),
        .is_data       (stream_data),
        .is_valid      (stream_valid),
        .is_ready      (stream_ready),
        .is_sop        (stream_startofpacket),
        .is_eop        (stream_endofpacket),
        .vid_clk       (vid_clk),
        .vid_data      (vid_data),
        .underflow     (vid_underflow),
        .vid_datavalid (vid_datavalid),
        .vid_v_sync    (vid_v_sync),
        .vid_h_sync    (vid_h_sync),
        .vid_f         (vid_f),
        .vid_h         (vid_h),
        .vid_v         (vid_v)
    );

    alt_vipvfr131_vfr #(
        .BITS_PER_PIXEL_PER_COLOR_PLANE (8),
        .NUMBER_OF_CHANNELS_IN_PARALLEL (4),
        .NUMBER_OF_CHANNELS_IN_SEQUENCE (1),
        .MAX_IMAGE_WIDTH                (1024),
        .MAX_IMAGE_HEIGHT               (768),
        .MEM_PORT_WIDTH                 (128),
        .RMASTER_FIFO_DEPTH             (64),
        .RMASTER_BURST_TARGET           (32),
        .CLOCKS_ARE_SEPARATE            (1)
    ) i_frame_reader (
        .clock                (stream_clk),
        .reset                (stream_reset),
        .master_clock         (master_clk),
        .master_reset         (master_reset),
        .slave_address        (control_address),
        .slave_write          (control_write),
        .slave_writedata      (control_writedata),
        .slave_read           (control_read),
        .slave_readdata       (control_readdata),
        .slave_irq            (),
        .dout_data            (stream_data),
        .dout_valid           (stream_valid),
        .dout_ready           (stream_ready),
        .dout_startofpacket   (stream_startofpacket),
        .dout_endofpacket     (stream_endofpacket),
        .master_address       (master_address),
        .master_burstcount    (master_burstcount),
        .master_readdata      (master_readdata),
        .master_read          (master_read),
        .master_readdatavalid (master_readdatavalid),
        .master_waitrequest   (master_waitrequest)
    );
endmodule
