package require -exact qsys 12.0

set_module_property NAME legacy_de1_video
set_module_property DISPLAY_NAME "Legacy DE1-SoC Linux Framebuffer Video"
set_module_property VERSION 1.0
set_module_property GROUP "DE1-SoC Video"
set_module_property AUTHOR "Terasic wrapper"
set_module_property DESCRIPTION "Wraps the generated Quartus 16 frame-reader and clocked-video RTL for Quartus 25.1 Platform Designer."
set_module_property INSTANTIATE_IN_SYSTEM_MODULE true
set_module_property EDITABLE false

add_fileset quartus_synth QUARTUS_SYNTH ""
set_fileset_property quartus_synth TOP_LEVEL legacy_video_wrapper
add_fileset_file legacy_video_wrapper.sv SYSTEM_VERILOG PATH ../../rtl/legacy_video_wrapper.sv TOP_LEVEL_FILE

add_fileset_file alt_vipvfr131_common_package.vhd VHDL PATH ../../soc_system/synthesis/submodules/alt_vipvfr131_common_package.vhd
add_fileset_file alt_vipvfr131_common_avalon_mm_bursting_master_fifo.vhd VHDL PATH ../../soc_system/synthesis/submodules/alt_vipvfr131_common_avalon_mm_bursting_master_fifo.vhd
add_fileset_file alt_vipvfr131_common_pulling_width_adapter.vhd VHDL PATH ../../soc_system/synthesis/submodules/alt_vipvfr131_common_pulling_width_adapter.vhd
add_fileset_file alt_vipvfr131_common_general_fifo.vhd VHDL PATH ../../soc_system/synthesis/submodules/alt_vipvfr131_common_general_fifo.vhd
add_fileset_file alt_vipvfr131_common_fifo_usedw_calculator.vhd VHDL PATH ../../soc_system/synthesis/submodules/alt_vipvfr131_common_fifo_usedw_calculator.vhd
add_fileset_file alt_vipvfr131_common_gray_clock_crosser.vhd VHDL PATH ../../soc_system/synthesis/submodules/alt_vipvfr131_common_gray_clock_crosser.vhd
add_fileset_file alt_vipvfr131_common_std_logic_vector_delay.vhd VHDL PATH ../../soc_system/synthesis/submodules/alt_vipvfr131_common_std_logic_vector_delay.vhd
add_fileset_file alt_vipvfr131_common_one_bit_delay.vhd VHDL PATH ../../soc_system/synthesis/submodules/alt_vipvfr131_common_one_bit_delay.vhd
add_fileset_file alt_vipvfr131_common_logic_fifo.vhd VHDL PATH ../../soc_system/synthesis/submodules/alt_vipvfr131_common_logic_fifo.vhd
add_fileset_file alt_vipvfr131_common_ram_fifo.vhd VHDL PATH ../../soc_system/synthesis/submodules/alt_vipvfr131_common_ram_fifo.vhd

add_fileset_file alt_vipvfr131_vfr.v VERILOG PATH ../../soc_system/synthesis/submodules/alt_vipvfr131_vfr.v
add_fileset_file alt_vipvfr131_vfr_controller.v VERILOG PATH ../../soc_system/synthesis/submodules/alt_vipvfr131_vfr_controller.v
add_fileset_file alt_vipvfr131_vfr_control_packet_encoder.v VERILOG PATH ../../soc_system/synthesis/submodules/alt_vipvfr131_vfr_control_packet_encoder.v
add_fileset_file alt_vipvfr131_prc.v VERILOG PATH ../../soc_system/synthesis/submodules/alt_vipvfr131_prc.v
add_fileset_file alt_vipvfr131_prc_core.v VERILOG PATH ../../soc_system/synthesis/submodules/alt_vipvfr131_prc_core.v
add_fileset_file alt_vipvfr131_prc_read_master.v VERILOG PATH ../../soc_system/synthesis/submodules/alt_vipvfr131_prc_read_master.v
add_fileset_file alt_vipvfr131_common_avalon_mm_master.v VERILOG PATH ../../soc_system/synthesis/submodules/alt_vipvfr131_common_avalon_mm_master.v
add_fileset_file alt_vipvfr131_common_unpack_data.v VERILOG PATH ../../soc_system/synthesis/submodules/alt_vipvfr131_common_unpack_data.v
add_fileset_file alt_vipvfr131_common_avalon_mm_slave.v VERILOG PATH ../../soc_system/synthesis/submodules/alt_vipvfr131_common_avalon_mm_slave.v
add_fileset_file alt_vipvfr131_common_stream_output.v VERILOG PATH ../../soc_system/synthesis/submodules/alt_vipvfr131_common_stream_output.v
add_fileset_file alt_vipvfr131_vfr.sdc SDC PATH ../../soc_system/synthesis/submodules/alt_vipvfr131_vfr.sdc

add_fileset_file alt_vipitc131_IS2Vid.sv SYSTEM_VERILOG PATH ../../soc_system/synthesis/submodules/alt_vipitc131_IS2Vid.sv
add_fileset_file alt_vipitc131_IS2Vid_mode_banks.sv SYSTEM_VERILOG PATH ../../soc_system/synthesis/submodules/alt_vipitc131_IS2Vid_mode_banks.sv
add_fileset_file alt_vipitc131_IS2Vid_sync_compare.v VERILOG PATH ../../soc_system/synthesis/submodules/alt_vipitc131_IS2Vid_sync_compare.v
add_fileset_file alt_vipitc131_IS2Vid_calculate_mode.v VERILOG PATH ../../soc_system/synthesis/submodules/alt_vipitc131_IS2Vid_calculate_mode.v
add_fileset_file alt_vipitc131_IS2Vid_control.v VERILOG PATH ../../soc_system/synthesis/submodules/alt_vipitc131_IS2Vid_control.v
add_fileset_file alt_vipitc131_IS2Vid_statemachine.v VERILOG PATH ../../soc_system/synthesis/submodules/alt_vipitc131_IS2Vid_statemachine.v
add_fileset_file alt_vipitc131_common_fifo.v VERILOG PATH ../../soc_system/synthesis/submodules/alt_vipitc131_common_fifo.v
add_fileset_file alt_vipitc131_common_generic_count.v VERILOG PATH ../../soc_system/synthesis/submodules/alt_vipitc131_common_generic_count.v
add_fileset_file alt_vipitc131_common_to_binary.v VERILOG PATH ../../soc_system/synthesis/submodules/alt_vipitc131_common_to_binary.v
add_fileset_file alt_vipitc131_common_sync.v VERILOG PATH ../../soc_system/synthesis/submodules/alt_vipitc131_common_sync.v
add_fileset_file alt_vipitc131_common_trigger_sync.v VERILOG PATH ../../soc_system/synthesis/submodules/alt_vipitc131_common_trigger_sync.v
add_fileset_file alt_vipitc131_common_sync_generation.v VERILOG PATH ../../soc_system/synthesis/submodules/alt_vipitc131_common_sync_generation.v
add_fileset_file alt_vipitc131_common_frame_counter.v VERILOG PATH ../../soc_system/synthesis/submodules/alt_vipitc131_common_frame_counter.v
add_fileset_file alt_vipitc131_common_sample_counter.v VERILOG PATH ../../soc_system/synthesis/submodules/alt_vipitc131_common_sample_counter.v
add_fileset_file alt_vipitc131_cvo.sdc SDC PATH ../../soc_system/synthesis/submodules/alt_vipitc131_cvo.sdc

add_interface stream_clk clock end
set_interface_property stream_clk clockRate 130000000
add_interface_port stream_clk stream_clk clk Input 1

add_interface stream_reset reset end
set_interface_property stream_reset associatedClock stream_clk
set_interface_property stream_reset synchronousEdges DEASSERT
add_interface_port stream_reset stream_reset reset Input 1

add_interface master_clk clock end
set_interface_property master_clk clockRate 50000000
add_interface_port master_clk master_clk clk Input 1

add_interface master_reset reset end
set_interface_property master_reset associatedClock master_clk
set_interface_property master_reset synchronousEdges DEASSERT
add_interface_port master_reset master_reset reset Input 1

add_interface control avalon end
set_interface_property control addressAlignment NATIVE
set_interface_property control addressUnits WORDS
set_interface_property control associatedClock stream_clk
set_interface_property control associatedReset stream_reset
set_interface_property control explicitAddressSpan 32
set_interface_property control readLatency 0
add_interface_port control control_address address Input 5
add_interface_port control control_read read Input 1
add_interface_port control control_readdata readdata Output 32
add_interface_port control control_write write Input 1
add_interface_port control control_writedata writedata Input 32

add_interface master avalon start
set_interface_property master addressUnits SYMBOLS
set_interface_property master associatedClock master_clk
set_interface_property master associatedReset master_reset
set_interface_property master burstOnBurstBoundariesOnly false
set_interface_property master doStreamReads false
set_interface_property master linewrapBursts false
set_interface_property master maximumPendingReadTransactions 64
set_interface_property master readLatency 0
add_interface_port master master_address address Output 32
add_interface_port master master_burstcount burstcount Output 6
add_interface_port master master_read read Output 1
add_interface_port master master_readdata readdata Input 128
add_interface_port master master_readdatavalid readdatavalid Input 1
add_interface_port master master_waitrequest waitrequest Input 1

add_interface clocked_video conduit end
add_interface_port clocked_video vid_clk export Input 1
add_interface_port clocked_video vid_data export Output 32
add_interface_port clocked_video vid_underflow export Output 1
add_interface_port clocked_video vid_datavalid export Output 1
add_interface_port clocked_video vid_v_sync export Output 1
add_interface_port clocked_video vid_h_sync export Output 1
add_interface_port clocked_video vid_f export Output 1
add_interface_port clocked_video vid_h export Output 1
add_interface_port clocked_video vid_v export Output 1
