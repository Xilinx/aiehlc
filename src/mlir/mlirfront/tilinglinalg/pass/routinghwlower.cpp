/******************************************************************************
 * Copyright (C) 2025 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/

#include "routinghwlower.h"
#include "routinghw_pkt_slot.h"
struct EnableExtToAieShimPortpattern: public ConversionPattern {
    explicit EnableExtToAieShimPortpattern(MLIRContext* ctx, LLVMTypeConverter &converter, RoutingTopology & router) :
        ConversionPattern(routinghw::EnableExtToAieShimPort::getOperationName(), 1, ctx), typeconverter(converter), router_(router) {

    }
    LogicalResult matchAndRewrite(Operation *op , ArrayRef<Value> operands, ConversionPatternRewriter& rewriter) const override{
        auto shimtileoprand = operands[0];
        auto shimtileop = shimtileoprand.getDefiningOp();
        //get the enable ext to aie port attribute
        int32_t portdirection=-1, portidx = -1;
        if (auto pd = op->getAttrOfType<IntegerAttr>("portdirection")) {
            portdirection = pd.getInt();
        }
        if (auto pi = op->getAttrOfType<IntegerAttr>("portidx")) {
            portidx = pi.getInt();
        }
        // get the tilecreate parameter
        // Access attributes by name
        int32_t rowValue=-1, colValue=-1;
        if (auto shimop = dyn_cast<routinghw::TileCreate>(shimtileop)) {
            if (auto colAttr = shimop->getAttrOfType<IntegerAttr>("col")) {
                colValue = colAttr.getInt();
            } 
            if (auto rowAttr = shimop->getAttrOfType<IntegerAttr>("row")) {
                rowValue = rowAttr.getInt();
            }
        } else if (auto shimop = dyn_cast<IOShimTileCreate>(shimtileop)){
            if (auto colAttr = shimop->getAttrOfType<IntegerAttr>("col")) {
                colValue = colAttr.getInt();
            } 
            if (auto rowAttr = shimop->getAttrOfType<IntegerAttr>("row")) {
                rowValue = rowAttr.getInt();
            }
        }
        auto colConstOp = rewriter.create<emitc::ConstantOp>(op->getLoc(), rewriter.getI32Type(),rewriter.getI32IntegerAttr(colValue));
        auto rowConstOp = rewriter.create<emitc::ConstantOp>(op->getLoc(),rewriter.getI32Type(), rewriter.getI32IntegerAttr(rowValue));

        auto tileLocType = emitc::OpaqueType::get(rewriter.getContext(), "XAie_LocType");

        auto tileLocOp = rewriter.create<emitc::CallOp>(
            op->getLoc(), "XAie_TileLoc", TypeRange{tileLocType}, 
            ValueRange{colConstOp, rowConstOp});

        // get the device instance from parent function's first argument (XAie_DevInst* dev)
        auto parentFunc = op->getParentOfType<func::FuncOp>();
        Value deviceInst = parentFunc.getArgument(0);

        Value arg0 = rewriter.create<mlir::emitc::ConstantOp>(op->getLoc(), rewriter.getI32Type(),rewriter.getI32IntegerAttr(portidx));
        if (auto plw = op->getAttrOfType<IntegerAttr>("routinghw.pl_width")) {
            // PLIO (dataflow plan, AIEHLC_PLAN_PL_COLS): the PL input port of a data mover, not the shim DMA -- the PL
            // interface at its width (128 bits: channels portidx and portidx + 1), then the port into the switch.
            Value width = rewriter.create<mlir::emitc::ConstantOp>(
                op->getLoc(), emitc::OpaqueType::get(rewriter.getContext(), "XAie_PlIfWidth"),
                emitc::OpaqueAttr::get(rewriter.getContext(),
                                       plw.getInt() == 128 ? "PLIF_WIDTH_128" : "PLIF_WIDTH_64"));
            rewriter.create<mlir::emitc::CallOpaqueOp>(op->getLoc(), TypeRange{rewriter.getI32Type()},
                                                       "XAie_PlToAieIntfEnable",
                                                       ValueRange{deviceInst, tileLocOp.getResult(0), arg0, width});
            if (portidx == 2 || portidx == 3 || portidx == 6 || portidx == 7) // the ports shared with the shim DMA
                rewriter.create<mlir::emitc::CallOpaqueOp>(op->getLoc(), TypeRange{rewriter.getI32Type()},
                                                           "XAie_EnablePlToAieStrmPort",
                                                           ValueRange{deviceInst, tileLocOp.getResult(0), arg0});
            rewriter.eraseOp(op);
            return success();
        }
        StringRef callee = "XAie_EnableShimDmaToAieStrmPort";
        auto callOp = rewriter.create<mlir::emitc::CallOp>(op->getLoc(), callee, TypeRange{rewriter.getI32Type()},
                                                           ValueRange{deviceInst, tileLocOp.getResult(0), arg0});

        rewriter.eraseOp(op);
        return success();
    }

private:
    LLVMTypeConverter& typeconverter;
    RoutingTopology & router_;
};

struct EnableAieToExtShimPortpattern: public ConversionPattern {
    explicit EnableAieToExtShimPortpattern(MLIRContext* ctx, LLVMTypeConverter &converter, RoutingTopology & router) :
        ConversionPattern(routinghw::EnableAieToExtShimPort::getOperationName(), 1, ctx), typeconverter(converter), router_(router) {

    }
    LogicalResult matchAndRewrite(Operation *op , ArrayRef<Value> operands, ConversionPatternRewriter& rewriter) const override{
        //rewriter.eraseOp(op);
        //return success();
        auto shimtileoprand = operands[0];
        auto shimtileop = shimtileoprand.getDefiningOp();
        //get the enable ext to aie port attribute
        int32_t portdirection=-1, portidx = -1;
        if (auto pd = op->getAttrOfType<IntegerAttr>("portdirection")) {
            portdirection = pd.getInt();
        }
        if (auto pi = op->getAttrOfType<IntegerAttr>("portidx")) {
            portidx = pi.getInt();
        }
        // get the tilecreate parameter
        // Access attributes by name
        int32_t rowValue=-1, colValue=-1;
        if (auto colAttr = shimtileop->getAttrOfType<IntegerAttr>("col")) {
            colValue = colAttr.getInt();
        } 
        if (auto rowAttr = shimtileop->getAttrOfType<IntegerAttr>("row")) {
            rowValue = rowAttr.getInt();
        }
        auto colConstOp = rewriter.create<emitc::ConstantOp>(op->getLoc(), rewriter.getI32Type(),rewriter.getI32IntegerAttr(colValue));
        auto rowConstOp = rewriter.create<emitc::ConstantOp>(op->getLoc(),rewriter.getI32Type(), rewriter.getI32IntegerAttr(rowValue));

        auto tileLocType = emitc::OpaqueType::get(rewriter.getContext(), "XAie_LocType");

        auto tileLocOp = rewriter.create<emitc::CallOp>(
            op->getLoc(), "XAie_TileLoc", TypeRange{tileLocType}, 
            ValueRange{colConstOp, rowConstOp});

        // get the device instance from parent function's first argument (XAie_DevInst* dev)
        auto parentFunc = op->getParentOfType<func::FuncOp>();
        Value deviceInst = parentFunc.getArgument(0);

        StringRef callee = "XAie_EnableAieToShimDmaStrmPort";
        Value arg0 = rewriter.create<mlir::emitc::ConstantOp>(op->getLoc(), rewriter.getI32Type(),rewriter.getI32IntegerAttr(portidx));
        auto callOp = rewriter.create<mlir::emitc::CallOp>(op->getLoc(), callee, TypeRange{rewriter.getI32Type()},
                                                           ValueRange{deviceInst, tileLocOp.getResult(0), arg0});

        rewriter.eraseOp(op);
        return success();
    }

private:
    LLVMTypeConverter& typeconverter;
    RoutingTopology & router_;
};

//ConnectStreamPktSwitchPort
struct ConnectStreamPktSwitchPortpattern: public ConversionPattern {
    explicit ConnectStreamPktSwitchPortpattern(MLIRContext* ctx, LLVMTypeConverter &converter, RoutingTopology & router) :
        ConversionPattern(routinghw::ConnectStreamPktSwitchPort::getOperationName(), 1, ctx), typeconverter(converter), router_(router) {

    }
    LogicalResult matchAndRewrite(Operation *op , ArrayRef<Value> operands, ConversionPatternRewriter& rewriter) const override{
        auto tileoprand = operands[0];
        auto tileop = tileoprand.getDefiningOp();
        
        int32_t rowValue=-1, colValue=-1;
        if (auto colAttr = tileop->getAttrOfType<IntegerAttr>("col")) {
            colValue = colAttr.getInt();
        } 
        if (auto rowAttr = tileop->getAttrOfType<IntegerAttr>("row")) {
            rowValue = rowAttr.getInt();
        }
        /*
         I32:$curtile,
        StrAttr:$receiveslavedirection,
        I32Attr:$receiveslaveportidx,
        I32Attr:$receiveslavepktid,
        I32Attr:$receiveslavepkttype,
        I32Attr:$localdmaportidx,
        I32Attr:$localdmapktid,
        I32Attr:$localdmapkttype,
        StrAttr:$forwardmasterdirection,
        I32Attr:$forwardmasterportidx
         */

        int32_t masterportdirection=-1, masterportidx = -1,slaveportdirection=-1, slaveportidx = -1;
        std::string masterportdirectionstr="fixme",slaveportdirectionstr="fixme";
        if (auto pd = op->getAttrOfType<StringAttr>("forwardmasterdirection")) {
            masterportdirectionstr = pd.getValue().str();
        }
        if (auto pi = op->getAttrOfType<IntegerAttr>("forwardmasterportidx")) {
            masterportidx = pi.getInt();
        }

        if (auto pd = op->getAttrOfType<StringAttr>("receiveslavedirection")) {
            slaveportdirectionstr = pd.getValue().str();
        }
        if (auto pi = op->getAttrOfType<IntegerAttr>("receiveslaveportidx")) {
            slaveportidx = pi.getInt();
        }

        int32_t slave_pkt_idx = 0, slave_pkt_type = 0;

        if (auto pd = op->getAttrOfType<IntegerAttr>("receiveslavepktid")) {
            slave_pkt_idx = pd.getInt();
        }
        if (auto pi = op->getAttrOfType<IntegerAttr>("receiveslavepkttype")) {
            slave_pkt_type = pi.getInt();
        }


        int32_t dma_pkt_idx = 0, dma_pkt_type = 0, dma_port_num, dma_port_slot_num = 0;
        std::string dmadirectionstr="fixme";

        if (auto pdma = op->getAttrOfType<StringAttr>("localdmadirection")) {
            dmadirectionstr = pdma.getValue().str();
        }

        // Local stream-switch sink port the packet terminates into.
        // "DMA" (default) => S2MM data path; "CTRL" => control-packet register
        // write via the tile's CTRL master stream-switch port. For CTRL the
        // termination is a master-port enable (mirroring the driver's
        // _XAie_LoadElfStrmSwFromMemPkt), and the control header must be
        // preserved so the CTRL decoder can read the target address.
        std::string localsinkportstr = "DMA";
        if (auto plsp = op->getAttrOfType<StringAttr>("localsinkport")) {
            localsinkportstr = plsp.getValue().str();
        }
        bool isCtrlSink = (localsinkportstr == "CTRL");

        if (auto pd = op->getAttrOfType<IntegerAttr>("localdmapktid")) {
            dma_pkt_idx = pd.getInt();
        }
        if (auto pi = op->getAttrOfType<IntegerAttr>("localdmapkttype")) {
            dma_pkt_type = pi.getInt();
        }

        if (auto pn = op->getAttrOfType<IntegerAttr>("localdmaportidx")) {
            dma_port_num = pn.getInt();
        }

        auto recvSlot = routinghw::pktslot::recvSlaveFromOp(op);
        auto dmaSlot = routinghw::pktslot::localDmaFromOp(op);
        auto fwdMaster = routinghw::pktslot::forwardMasterFromOp(op);
        dma_port_slot_num = dmaSlot.slot;

        auto dropheader = "XAIE_SS_PKT_DROP_HEADER";
        auto nodropheader = "XAIE_SS_PKT_DONOT_DROP_HEADER";

        auto colConstOp = rewriter.create<emitc::ConstantOp>(op->getLoc(), rewriter.getI32Type(),rewriter.getI32IntegerAttr(colValue));
        auto rowConstOp = rewriter.create<emitc::ConstantOp>(op->getLoc(),rewriter.getI32Type(), rewriter.getI32IntegerAttr(rowValue));

        auto tileLocType = emitc::OpaqueType::get(rewriter.getContext(), "XAie_LocType");

        auto tileLocOp = rewriter.create<emitc::CallOp>(
            op->getLoc(), "XAie_TileLoc", TypeRange{tileLocType}, 
            ValueRange{colConstOp, rowConstOp});

        // get the device instance from parent function's first argument (XAie_DevInst* dev)
        auto parentFunc = op->getParentOfType<func::FuncOp>();
        Value deviceInst = parentFunc.getArgument(0);
        //slave port enable
        StringRef calleeS = "XAie_StrmPktSwSlaveSlotEnable";
         //string type
        mlir::Type stringType1 = mlir::emitc::PointerType::get(rewriter.getI8Type());
       // /*
        auto packetType = emitc::OpaqueType::get(rewriter.getContext(), "XAie_Packet");

        // Use XAie_PacketInit(id, type) — C++-compatible function call
        std::string slavePktStr =
            "XAie_PacketInit(" + std::to_string(slave_pkt_idx) + ", " + std::to_string(slave_pkt_type) + ")";
        auto packetLocOp = rewriter.create<emitc::ConstantOp>(
            op->getLoc(), packetType, emitc::OpaqueAttr::get(rewriter.getContext(), slavePktStr));

        std::string dmaPktStr =
            "XAie_PacketInit(" + std::to_string(dma_pkt_idx) + ", " + std::to_string(dma_pkt_type) + ")";
        auto packetLocDMAOp = rewriter.create<emitc::ConstantOp>(
            op->getLoc(), packetType, emitc::OpaqueAttr::get(rewriter.getContext(), dmaPktStr));

        Value slaveport = rewriter.create<mlir::emitc::ConstantOp>(op->getLoc(), stringType1,
                                        mlir::emitc::OpaqueAttr::get(rewriter.getContext(), slaveportdirectionstr));
        Value dmaport = rewriter.create<mlir::emitc::ConstantOp>(op->getLoc(), stringType1,
                                        mlir::emitc::OpaqueAttr::get(rewriter.getContext(), "DMA"));
        Value mask = rewriter.create<mlir::emitc::ConstantOp>(op->getLoc(), rewriter.getI32Type(),
                                                              rewriter.getI32IntegerAttr(recvSlot.mask));
        Value msel = rewriter.create<mlir::emitc::ConstantOp>(op->getLoc(), rewriter.getI32Type(),
                                                              rewriter.getI32IntegerAttr(recvSlot.msel));
        Value abitr = rewriter.create<mlir::emitc::ConstantOp>(op->getLoc(), rewriter.getI32Type(),
                                                               rewriter.getI32IntegerAttr(recvSlot.arbiter));

        Value slaveidx = rewriter.create<mlir::emitc::ConstantOp>(op->getLoc(), rewriter.getI32Type(),
                                                                  rewriter.getI32IntegerAttr(slaveportidx));
        Value slaveslotnum = rewriter.create<mlir::emitc::ConstantOp>(op->getLoc(), rewriter.getI32Type(),
                                                                      rewriter.getI32IntegerAttr(recvSlot.slot));
        Value dmamask = rewriter.create<mlir::emitc::ConstantOp>(op->getLoc(), rewriter.getI32Type(),
                                                                 rewriter.getI32IntegerAttr(dmaSlot.mask));
        StringRef calleeSPE = "XAie_StrmPktSwSlavePortEnable";
        //receive pkt from neighbor
        if (PortDirectiontoString(PortDirection::NONE) != slaveportdirectionstr) {
            auto callOpSPort = rewriter.create<mlir::emitc::CallOp>(
                op->getLoc(), calleeS, TypeRange{rewriter.getI32Type()},
                ValueRange{deviceInst, tileLocOp.getResult(0), slaveport, slaveidx, slaveslotnum,
                           packetLocOp.getResult(), mask, msel, abitr});
            // Enable the slave port itself (port-level gate, register 0x3F100+port*4 bit[31])
            rewriter.create<mlir::emitc::CallOp>(op->getLoc(), calleeSPE, TypeRange{rewriter.getI32Type()},
                                                 ValueRange{deviceInst, tileLocOp.getResult(0), slaveport, slaveidx});
        }

        if ( PortDirectiontoString(PortDirection::NONE) != dmadirectionstr) {

            Value dmaportn = rewriter.create<mlir::emitc::ConstantOp>(op->getLoc(), rewriter.getI32Type(),rewriter.getI32IntegerAttr(dma_port_num));
            Value dmaportslotn = rewriter.create<mlir::emitc::ConstantOp>(op->getLoc(), rewriter.getI32Type(),rewriter.getI32IntegerAttr(dma_port_slot_num));
            auto callOpDMA = rewriter.create<mlir::emitc::CallOp>(
                op->getLoc(), calleeS, TypeRange{rewriter.getI32Type()},
                ValueRange{deviceInst, tileLocOp.getResult(0), dmaport, dmaportn, dmaportslotn,
                           packetLocDMAOp.getResult(), dmamask, msel, abitr});
            // Enable the DMA slave port itself (port-level gate, register 0x3F104 bit[31])
            rewriter.create<mlir::emitc::CallOp>(op->getLoc(), calleeSPE, TypeRange{rewriter.getI32Type()},
                                                 ValueRange{deviceInst, tileLocOp.getResult(0), dmaport, dmaportn});
        }
          
        //*///*
        //master port enable
        StringRef calleeM = "XAie_StrmPktSwMstrPortEnable";
         //string type
        mlir::Type stringType2 = mlir::emitc::PointerType::get(rewriter.getI8Type());
        // For a control-packet terminal sink, the packet ends at the tile's CTRL
        // master stream-switch port (idx 0) instead of the forwarding data master.
        // This mirrors _XAie_LoadElfStrmSwFromMemPkt in the driver, which enables
        // the CTRL master so the control-packet header/data drive an in-tile
        // register/memory write.
        std::string effMasterDirStr = isCtrlSink ? std::string("CTRL") : masterportdirectionstr;
        int32_t effMasterIdx = isCtrlSink ? 0 : masterportidx;
        if (PortDirectiontoString(PortDirection::NONE) != effMasterDirStr) {
            Value masterport = rewriter.create<mlir::emitc::ConstantOp>(
                op->getLoc(), stringType2, mlir::emitc::OpaqueAttr::get(rewriter.getContext(), effMasterDirStr));
            Value masteridx = rewriter.create<mlir::emitc::ConstantOp>(op->getLoc(), rewriter.getI32Type(),
                                                                       rewriter.getI32IntegerAttr(effMasterIdx));

            Value msel2 = rewriter.create<mlir::emitc::ConstantOp>(op->getLoc(), rewriter.getI32Type(),
                                                                   rewriter.getI32IntegerAttr(fwdMaster.mselEn));
            Value abitr2 = rewriter.create<mlir::emitc::ConstantOp>(op->getLoc(), rewriter.getI32Type(),
                                                                    rewriter.getI32IntegerAttr(fwdMaster.arbiter));

            // DROP_HEADER only at the PKT→CIRC transition (last PKT hop),
            // UNLESS preserveheader=true (OOO mode needs headers at shim S2MM).
            // The transition op has both slave=NONE and DMA=NONE (it's the second op
            // of the last PKT tile, created by ParseTheCCTRoutingPath).
            // Intermediate PKT hops must preserve the header so the next PKT slave
            // can read it; dropping early causes the downstream PKT switch to consume
            // a data word as a fake header, losing one element per BD.
            // Control-packet sinks (CTRL) must ALWAYS preserve the header so the
            // CTRL decoder can read the target address/size from the control header.
            bool preserveHeader = false;
            if (auto phAttr = op->getAttrOfType<BoolAttr>("preserveheader"))
                preserveHeader = phAttr.getValue();
            bool isLastPktHop = (slaveportdirectionstr == PortDirectiontoString(PortDirection::NONE) &&
                                 dmadirectionstr == PortDirectiontoString(PortDirection::NONE));
            // When preserveheader=true, always keep headers (OOO BD dispatch needs them).
            // CTRL sinks force header preservation regardless of hop position.
            auto headerPolicy = (isLastPktHop && !preserveHeader && !isCtrlSink) ? dropheader : nodropheader;
            Value dropheadervalue = rewriter.create<mlir::emitc::ConstantOp>(
                op->getLoc(), stringType1, mlir::emitc::OpaqueAttr::get(rewriter.getContext(), headerPolicy));
            auto callOpMport = rewriter.create<mlir::emitc::CallOp>(
                op->getLoc(), calleeM, TypeRange{rewriter.getI32Type()},
                ValueRange{deviceInst, tileLocOp.getResult(0), masterport, masteridx, dropheadervalue, abitr2, msel2});
        }
        //*/
        rewriter.eraseOp(op);
        return success();
    }

private:
    LLVMTypeConverter& typeconverter;
    RoutingTopology & router_;
};

struct ConnectStreamSingleSwitchPortpattern: public ConversionPattern {
    explicit ConnectStreamSingleSwitchPortpattern(MLIRContext* ctx, LLVMTypeConverter &converter, RoutingTopology & router) :
        ConversionPattern(routinghw::ConnectStreamSingleSwitchPort::getOperationName(), 1, ctx), typeconverter(converter), router_(router) {

    }
    LogicalResult matchAndRewrite(Operation *op , ArrayRef<Value> operands, ConversionPatternRewriter& rewriter) const override{
        auto tileoprand = operands[0];
        auto tileop = tileoprand.getDefiningOp();
        
        int32_t rowValue=-1, colValue=-1;
        //if (auto colAttr = tileop->getAttrOfType<IntegerAttr>("col")) {
        //    colValue = colAttr.getInt();
        //} 
        //if (auto rowAttr = tileop->getAttrOfType<IntegerAttr>("row")) {
        //    rowValue = rowAttr.getInt();
        //}
        ///*
        if (auto shimop = dyn_cast<routinghw::TileCreate>(tileop)) {
            if (auto colAttr = shimop->getAttrOfType<IntegerAttr>("col")) {
                colValue = colAttr.getInt();
            } 
            if (auto rowAttr = shimop->getAttrOfType<IntegerAttr>("row")) {
                rowValue = rowAttr.getInt();
            }
        } else if (auto shimop = dyn_cast<IOShimTileCreate>(tileop)){
            if (auto colAttr = shimop->getAttrOfType<IntegerAttr>("col")) {
                colValue = colAttr.getInt();
            } 
            if (auto rowAttr = shimop->getAttrOfType<IntegerAttr>("row")) {
                rowValue = rowAttr.getInt();
            }
        }
        //*/

        int32_t masterportdirection=-1, masterportidx = -1,slaveportdirection=-1, slaveportidx = -1;
        std::string masterportdirectionstr="fixme",slaveportdirectionstr="fixme";
        if (auto pd = op->getAttrOfType<StringAttr>("masterportdirection")) {
            masterportdirectionstr = pd.getValue().str();
        }
        if (auto pi = op->getAttrOfType<IntegerAttr>("masterportidx")) {
            masterportidx = pi.getInt();
        }

        if (auto pd = op->getAttrOfType<StringAttr>("slaveportdirection")) {
            slaveportdirectionstr = pd.getValue().str();
        }
        if (auto pi = op->getAttrOfType<IntegerAttr>("slaveportidx")) {
            slaveportidx = pi.getInt();
        }

        auto colConstOp = rewriter.create<emitc::ConstantOp>(op->getLoc(), rewriter.getI32Type(),rewriter.getI32IntegerAttr(colValue));
        auto rowConstOp = rewriter.create<emitc::ConstantOp>(op->getLoc(),rewriter.getI32Type(), rewriter.getI32IntegerAttr(rowValue));

        auto tileLocType = emitc::OpaqueType::get(rewriter.getContext(), "XAie_LocType");

        auto tileLocOp = rewriter.create<emitc::CallOp>(
            op->getLoc(), "XAie_TileLoc", TypeRange{tileLocType}, 
            ValueRange{colConstOp, rowConstOp});

        // get the device instance from parent function's first argument (XAie_DevInst* dev)
        auto parentFunc = op->getParentOfType<func::FuncOp>();
        Value deviceInst = parentFunc.getArgument(0);

        StringRef callee = "XAie_StrmConnCctEnable";
         //string type
        mlir::Type stringType = mlir::emitc::PointerType::get(rewriter.getI8Type());

        Value masterport = rewriter.create<mlir::emitc::ConstantOp>(op->getLoc(), stringType,
                                        mlir::emitc::OpaqueAttr::get(rewriter.getContext(), masterportdirectionstr));
        Value masteridx = rewriter.create<mlir::emitc::ConstantOp>(op->getLoc(), rewriter.getI32Type(),rewriter.getI32IntegerAttr(masterportidx));
        Value slaveport = rewriter.create<mlir::emitc::ConstantOp>(op->getLoc(), stringType,
                                        mlir::emitc::OpaqueAttr::get(rewriter.getContext(), slaveportdirectionstr));
        Value slaveidx = rewriter.create<mlir::emitc::ConstantOp>(op->getLoc(), rewriter.getI32Type(),rewriter.getI32IntegerAttr(slaveportidx));
        auto callOp = rewriter.create<mlir::emitc::CallOp>(
            op->getLoc(), callee, TypeRange{rewriter.getI32Type()},
            ValueRange{deviceInst, tileLocOp.getResult(0), slaveport, slaveidx, masterport, masteridx});

        rewriter.eraseOp(op);
        return success();
    }

private:
    LLVMTypeConverter& typeconverter;
    RoutingTopology & router_;
};

struct routingRoutingCreatePattern: public ConversionPattern {
    explicit routingRoutingCreatePattern(MLIRContext* ctx, LLVMTypeConverter &converter, RoutingTopology & router) :
        ConversionPattern(routing::RoutingCreate::getOperationName(), 1, ctx), typeconverter(converter), router_(router) {

    }
    LogicalResult matchAndRewrite(Operation *op , ArrayRef<Value> operands, ConversionPatternRewriter& rewriter) const override{
         // Preconditions for the simple lowering.
         auto getRoutingCreateOprandConst = [&] (Value operand) -> int {
            IntegerAttr intAttr;
            if (matchPattern(operand, m_Constant(&intAttr))) {
                auto concrete = intAttr.getInt();        // -> 0
                return concrete;
            }
            return 0;
        };
        auto loc = op->getLoc();
        
        // 1. Cast the generic 'Operation*' to your specific op type.
        auto routingOp = cast<routing::RoutingCreate>(op);
        auto memo = routingOp.getMemo();
        // 2. Get the single block from the op's region.
        mlir::Region &region = routingOp.getRegion();
        if (!llvm::hasSingleElement(region)) {
            return rewriter.notifyMatchFailure(op, "expected a single block in the region");
        }
        mlir::Block &bodyBlock = region.front();

        // 3. Find the terminator (yield) to get the results from the body.
        auto yieldOp = dyn_cast<routing::YieldOp>(bodyBlock.getTerminator());
        if (!yieldOp) {
            return rewriter.notifyMatchFailure(op, "region must end with a routing::YieldOp");
        }
        // These are the values that will replace the results of the routingOp.
        ValueRange yieldedValues = yieldOp.getODSOperands(0);
        //rewriter.setInsertionPoint(op);
        auto idx = getRoutingCreateOprandConst(operands[0]);
        std::ostringstream ostr;
        if (1) {// use if block
            // First, erase the default terminator in the 'then' block.
            auto trueAttr = rewriter.getBoolAttr(true);
            mlir::Value trueVal = rewriter.create<mlir::arith::ConstantOp>(loc, trueAttr);
            auto ifOp = rewriter.create<mlir::emitc::IfOp>(loc, trueVal, /*withElseRegion=*/false);
            rewriter.setInsertionPoint(ifOp);
            ostr << "\n//round is " << idx << " hw split in : " << memo.str() <<" -----------";
            auto open = rewriter.create<emitc::VerbatimOp>(loc, rewriter.getStringAttr(ostr.str()));
            auto& tblock = ifOp.getThenRegion().front();
            //remove block parameter
            Value idx = operands[0];
            ///auto& body = op->getRegion(0).front();
            //BlockArgument barg = body.getArgument(0);
            //rewriter.replaceAllUsesWith(barg, idx);
            /*
            llvm::errs() << "--- DEBUG: Contents of the 'then' block: ---\n";
            llvm::errs() << tblock << "\n";
            llvm::errs() << "--- END DEBUG ---\n";
            */
            //rewriter.eraseOp(tblock.getTerminator());
            // Then, merge the scopeOp's block into the now-empty 'then' block.
            rewriter.mergeBlocks(&bodyBlock, &tblock, operands);
            //rewriter.setInsertionPoint(yieldOp);
            //rewriter.create<mlir::emitc::YieldOp>(loc);
            rewriter.eraseOp(op);  
        } else { // use {} block
            ostr << "\n{ //round is " << idx << " -----------";
            auto open = rewriter.create<emitc::VerbatimOp>(loc, rewriter.getStringAttr(ostr.str()));
            // 4. Inline the body, remapping the region arguments to the NEW operands.
            // This is the key step: we use the 'operands' array passed into this function.
            rewriter.inlineBlockBefore(&bodyBlock, op, operands);
            rewriter.create<emitc::VerbatimOp>(loc, rewriter.getStringAttr("}\n"));
            // 5. Replace the original op with the values from the yield.
            // The conversion framework requires you to either erase or replace the original op.
            rewriter.replaceOp(op, yieldedValues);
            // 6. Clean up the now-obsolete yield op.
            rewriter.eraseOp(yieldOp);
  
        }
        return success();
    }

private:
    LLVMTypeConverter& typeconverter;
    RoutingTopology & router_;
};

//scf::ExecuteRegionOp
struct ScfExecuteRegionOpPattern: public ConversionPattern {
    explicit ScfExecuteRegionOpPattern(MLIRContext* ctx, LLVMTypeConverter &converter) :
        ConversionPattern(scf::ExecuteRegionOp::getOperationName(), 1, ctx), typeconverter(converter) {

    }
    LogicalResult matchAndRewrite(Operation *op , ArrayRef<Value> operands, ConversionPatternRewriter& rewriter) const override{
        auto loc = op->getLoc();
    // 1. Cast the generic 'Operation*' to your specific op type.
        auto seop = cast<scf::ExecuteRegionOp>(op);
        std::string memo;
        if (auto memoAttr = seop->getAttrOfType<mlir::StringAttr>("routing_memo")) {
            memo= memoAttr.getValue().str();
            llvm::errs() << "Successfully found memo: " << memo << "\n";
        }
        // 2. Get the single block from the op's region.
        mlir::Region &region = seop.getRegion();
        if (!llvm::hasSingleElement(region)) {
            return rewriter.notifyMatchFailure(op, "expected a single block in the region");
        }
        mlir::Block &bodyBlock = region.front();
        // 3. Find the terminator (yield) to get the results from the body.
        auto yieldOp = dyn_cast<scf::YieldOp>(bodyBlock.getTerminator());
        if (!yieldOp) {
            return rewriter.notifyMatchFailure(op, "region must end with a routing::YieldOp");
        }
        // These are the values that will replace the results of the routingOp.
        ValueRange yieldedValues = yieldOp.getODSOperands(0);
        //rewriter.setInsertionPoint(op);
        std::ostringstream ostr, ostrend;
        ostr << "\n{ //----routing creation in " << memo << " ----start-------";
        ostrend << "\n} //----routing creation in " << memo << " ----end-------\n";

        auto open = rewriter.create<emitc::VerbatimOp>(loc, rewriter.getStringAttr(ostr.str()));
        // 4. Inline the body, remapping the region arguments to the NEW operands.
        // This is the key step: we use the 'operands' array passed into this function.
        rewriter.inlineBlockBefore(&bodyBlock, op, operands);
        rewriter.create<emitc::VerbatimOp>(loc, rewriter.getStringAttr(ostrend.str()));
        // 5. Replace the original op with the values from the yield.
        // The conversion framework requires you to either erase or replace the original op.
        rewriter.replaceOp(op, yieldedValues);
        // 6. Clean up the now-obsolete yield op.
        rewriter.eraseOp(yieldOp);
  
        return success();
    }

private:
    LLVMTypeConverter& typeconverter;
};

struct IOShimTileCreatepattern: public ConversionPattern {
    explicit IOShimTileCreatepattern(MLIRContext* ctx, LLVMTypeConverter &converter, RoutingTopology & router) :
        ConversionPattern(routinghw::IOShimTileCreate::getOperationName(), 1, ctx), typeconverter(converter), router_(router) {

    }
    LogicalResult matchAndRewrite(Operation *op , ArrayRef<Value> operands, ConversionPatternRewriter& rewriter) const override{
        rewriter.eraseOp(op);
        return success();
    }

private:
    LLVMTypeConverter& typeconverter;
    RoutingTopology & router_;
};

struct RoutingYieldOp: public ConversionPattern {
    explicit RoutingYieldOp(MLIRContext* ctx, LLVMTypeConverter &converter) :
        ConversionPattern(routing::YieldOp::getOperationName(), 1, ctx), typeconverter(converter) {

    }
    LogicalResult matchAndRewrite(Operation *op , ArrayRef<Value> operands, ConversionPatternRewriter& rewriter) const override{
        //rewriter.eraseOp(op);
        auto constantOp = cast<routing::YieldOp>(op);
        rewriter.replaceOpWithNewOp<mlir::emitc::YieldOp>(op);
        return success();
    }

private:
    LLVMTypeConverter& typeconverter;
};

struct TileArrayHandleCreatepattern: public ConversionPattern {
    explicit TileArrayHandleCreatepattern(MLIRContext* ctx, LLVMTypeConverter &converter, RoutingTopology & router) :
        ConversionPattern(routinghw::TileArrayHandleCreate::getOperationName(), 1, ctx), typeconverter(converter), router_(router) {

    }
    LogicalResult matchAndRewrite(Operation *op , ArrayRef<Value> operands, ConversionPatternRewriter& rewriter) const override{
        rewriter.eraseOp(op);
        return success();
    }

private:
    LLVMTypeConverter& typeconverter;
    RoutingTopology & router_;
};

struct TileCreatepattern: public ConversionPattern {
    explicit TileCreatepattern(MLIRContext* ctx, LLVMTypeConverter &converter, RoutingTopology & router) :
        ConversionPattern(routinghw::TileCreate::getOperationName(), 1, ctx), typeconverter(converter), router_(router) {

    }
    LogicalResult matchAndRewrite(Operation *op , ArrayRef<Value> operands, ConversionPatternRewriter& rewriter) const override{
        rewriter.eraseOp(op);
        return success();
    }

private:
    LLVMTypeConverter& typeconverter;
    RoutingTopology & router_;
};

struct arithconstantconvert : public ConversionPattern {
    explicit arithconstantconvert(MLIRContext * ctx, LLVMTypeConverter &converter):
        ConversionPattern(arith::ConstantOp::getOperationName(),1, ctx), typeconverter(converter) {

        }
    LogicalResult matchAndRewrite(Operation* op, ArrayRef<Value> operands, ConversionPatternRewriter& rewriter ) const override {    
        //rewriter.eraseOp(op);
        //return success();
        auto constantOp = cast<mlir::arith::ConstantOp>(op);
        rewriter.replaceOpWithNewOp<mlir::emitc::ConstantOp>(op, constantOp.getType(), constantOp.getValue());
        return success();
    }
private:
    LLVMTypeConverter& typeconverter;
};

void declareAieTileFunction(mlir::ModuleOp module) {
  mlir::MLIRContext *context = module.getContext();
  mlir::OpBuilder builder(context);

  builder.setInsertionPointToStart(module.getBody());
  builder.create<mlir::emitc::IncludeOp>(module.getLoc(), "xaiengine.h", true);
  // 1. Define the custom `xaie_loc` type using emitc.opaque.
  mlir::Type xaieLocType = mlir::emitc::OpaqueType::get(context, "XAie_LocType");
  mlir::Type xaiepacket = mlir::emitc::OpaqueType::get(context, "XAie_Packet");
  auto devInstType = emitc::OpaqueType::get(context, "XAie_DevInst");
  auto devInstPtrType = emitc::PointerType::get(devInstType);
  mlir::Type i32Type = builder.getI32Type();
  //string type
  mlir::Type stringType = mlir::emitc::PointerType::get(builder.getI8Type());

  llvm::ArrayRef<mlir::Type> argTypes = {i32Type, i32Type};

  //auto funcType = mlir::FunctionType::get(context, argTypes, {xaieLocType});
  mlir::FunctionType funcType = builder.getFunctionType({i32Type, i32Type}, {xaieLocType});
  mlir::FunctionType getdevInstType = builder.getFunctionType({}, {devInstPtrType});
  mlir::FunctionType shimportenableType = builder.getFunctionType({devInstPtrType, xaieLocType, i32Type}, {i32Type});
  mlir::FunctionType tileconnectType = builder.getFunctionType({devInstPtrType, xaieLocType, stringType,i32Type,stringType,i32Type}, {i32Type});
  //driverStatus |= XAie_StrmPktSwSlaveSlotEnable(&DevInst, XAie_TileLoc(0, 4), DMA, 0, 0, {.PktId=0, .PktType=0}, 0x1f, 0, 0);
  mlir::FunctionType tilepksalveEnableType = builder.getFunctionType({devInstPtrType, xaieLocType, stringType,i32Type,i32Type, xaiepacket,i32Type,i32Type,i32Type}, {i32Type});
  //driverStatus |= XAie_StrmPktSwMstrPortEnable(&DevInst, XAie_TileLoc(0, 4), SOUTH, 3, XAIE_SS_PKT_DROP_HEADER, 0, 0x1);
  mlir::FunctionType tilepkmasterEnableType = builder.getFunctionType({devInstPtrType, xaieLocType, stringType,i32Type,stringType,i32Type,i32Type}, {i32Type});
  // XAie_StrmPktSwSlavePortEnable(DevInst*, TileLoc, StrmSwPortType, portNum) -> i32
  mlir::FunctionType tileSlavePortEnableType =
      builder.getFunctionType({devInstPtrType, xaieLocType, stringType, i32Type}, {i32Type});

  auto decl1 = builder.create<emitc::FuncOp>(module.getLoc(), "XAie_TileLoc", funcType);
  decl1.setVisibility(SymbolTable::Visibility::Private);

  auto decl3 = builder.create<emitc::FuncOp>(module.getLoc(), "XAie_EnableShimDmaToAieStrmPort", shimportenableType);
  decl3.setVisibility(SymbolTable::Visibility::Private);

  auto decl31 = builder.create<emitc::FuncOp>(module.getLoc(), "XAie_EnableAieToShimDmaStrmPort", shimportenableType);
  decl31.setVisibility(SymbolTable::Visibility::Private);

  auto decl4 = builder.create<emitc::FuncOp>(module.getLoc(), "XAie_StrmConnCctEnable", tileconnectType);
  decl4.setVisibility(SymbolTable::Visibility::Private);

  auto decl5 = builder.create<emitc::FuncOp>(module.getLoc(), "XAie_StrmPktSwSlaveSlotEnable", tilepksalveEnableType);
  decl5.setVisibility(SymbolTable::Visibility::Private);

  auto decl6 = builder.create<emitc::FuncOp>(module.getLoc(), "XAie_StrmPktSwMstrPortEnable", tilepkmasterEnableType);
  decl6.setVisibility(SymbolTable::Visibility::Private);

  auto decl7 = builder.create<emitc::FuncOp>(module.getLoc(), "XAie_StrmPktSwSlavePortEnable", tileSlavePortEnableType);
  decl7.setVisibility(SymbolTable::Visibility::Private);
}

void RoutingHWLowerPass::runOnOperation() {
    auto module = getOperation();
    auto& ctx = getContext();
    RewritePatternSet patterns(&ctx);
    ConversionTarget target(ctx);
    LLVMTypeConverter typeConverter(&ctx);
    target.addLegalDialect<mlir::LLVM::LLVMDialect>();
    //target.addIllegalOp<arith::ConstantOp>();
    //target.addIllegalOp<routing::RoutingCreate>();
    target.addIllegalOp<routinghw::EnableExtToAieShimPort>();
    target.addIllegalOp<routinghw::EnableAieToExtShimPort>();
    target.addIllegalOp<routinghw::ConnectStreamSingleSwitchPort>();
    target.addIllegalOp<routinghw::ConnectStreamPktSwitchPort>();
    target.addIllegalOp<routinghw::TileCreate>();
    target.addIllegalOp<routinghw::IOShimTileCreate>();
    target.addIllegalOp<routinghw::TileArrayHandleCreate>();
    target.addLegalDialect<mlir::emitc::EmitCDialect>();

    //add header
    // The headers to add
    
    if (auto mop = dyn_cast<ModuleOp>(*module)) {
        declareAieTileFunction(mop);
    }
 ///*
    //target.addIllegalDialect<routinghw::RoutingHWDialect>();
    llvm::outs() << "RoutingHWLowerPass::runOnOperation\n";
    patterns.add<EnableExtToAieShimPortpattern>(&ctx,typeConverter,rtopology_);
    patterns.add<EnableAieToExtShimPortpattern>(&ctx,typeConverter,rtopology_);
    patterns.add<ConnectStreamSingleSwitchPortpattern>(&ctx,typeConverter,rtopology_);
    patterns.add<ConnectStreamPktSwitchPortpattern>(&ctx,typeConverter,rtopology_);
    patterns.add<TileCreatepattern>(&ctx,typeConverter,rtopology_);
    patterns.add<IOShimTileCreatepattern>(&ctx,typeConverter,rtopology_);
    patterns.add<TileArrayHandleCreatepattern>(&ctx,typeConverter,rtopology_);
    patterns.add<routingRoutingCreatePattern>(&ctx,typeConverter,rtopology_);
    patterns.add<arithconstantconvert>(&ctx,typeConverter);
    patterns.add<RoutingYieldOp>(&ctx,typeConverter);
    patterns.add<ScfExecuteRegionOpPattern>(&ctx,typeConverter);
    
    if (failed(applyPartialConversion(module, target, std::move(patterns)))) {
        llvm::outs() << "applyPartialConversion failed\n";
    }

    //remove the dead code

    mlir::RewritePatternSet patternscde(&ctx);
    for (auto* dialect : ctx.getLoadedDialects()) {
        dialect->getCanonicalizationPatterns(patternscde);
    }
    for (mlir::RegisteredOperationName op : ctx.getRegisteredOperations()) {
        op.getCanonicalizationPatterns(patternscde, &ctx);
    }
    // Apply the patterns greedily. This will simplify and clean up the IR.
    if (mlir::failed(mlir::applyPatternsGreedily(module, std::move(patternscde)))) {
        signalPassFailure();
    }
};