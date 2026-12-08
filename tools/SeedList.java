// SeedList.java — disassemble + create functions at the hex addresses given as script args,
// so auto-analysis can work outward from known-code islands in a raw binary.
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.app.cmd.disassemble.DisassembleCommand;
import ghidra.app.cmd.function.CreateFunctionCmd;

public class SeedList extends GhidraScript {
    @Override
    public void run() throws Exception {
        for (String a : getScriptArgs()) {
            Address addr = currentProgram.getAddressFactory().getAddress(a);
            new DisassembleCommand(addr, null, true).applyTo(currentProgram, monitor);
            new CreateFunctionCmd(addr).applyTo(currentProgram, monitor);
            println("SeedList: seeded " + addr);
        }
    }
}
