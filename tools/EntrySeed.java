// EntrySeed.java — seed disassembly at the image base for raw binaries (e.g. DC 1ST_READ.BIN),
// then let auto-analysis follow the flow before the export post-script runs.
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.app.cmd.disassemble.DisassembleCommand;
import ghidra.app.cmd.function.CreateFunctionCmd;

public class EntrySeed extends GhidraScript {
    @Override
    public void run() throws Exception {
        Address entry = currentProgram.getMinAddress();
        new DisassembleCommand(entry, null, true).applyTo(currentProgram, monitor);
        new CreateFunctionCmd(entry).applyTo(currentProgram, monitor);
        println("EntrySeed: seeded at " + entry);
    }
}
