// Read-only: exports what the recompiler needs from the analyzed program into a folder you choose (data/ in this repository):
//   functions.tsv  entry \t name \t body ranges (start-end inclusive, comma separated)
//   insns.tsv      address \t raw word (hex) \t Ghidra mnemonic   (every instruction in a function)
//   jumps.tsv      address of an indirect jump (not jr ra) \t comma-separated computed targets
//   blocks.tsv     memory block name \t start \t size \t initialized \t exec
import java.io.*;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.mem.*;
import ghidra.program.model.symbol.*;

public class ExportForRecomp extends GhidraScript {
	@Override
	protected void run() throws Exception {
		String dir = askDirectory("Folder for the tables (data/)", "Export").getAbsolutePath() + "/";
		Listing listing = currentProgram.getListing();
		int nf = 0, ni = 0, nj = 0;
		try (PrintWriter fw = new PrintWriter(new FileWriter(dir + "functions.tsv"));
			 PrintWriter iw = new PrintWriter(new BufferedWriter(new FileWriter(dir + "insns.tsv")));
			 PrintWriter jw = new PrintWriter(new FileWriter(dir + "jumps.tsv"))) {
			for (Function f : currentProgram.getFunctionManager().getFunctions(true)) {
				if (f.isExternal() || f.isThunk()) continue;
				StringBuilder ranges = new StringBuilder();
				for (AddressRange r : f.getBody()) {
					if (ranges.length() > 0) ranges.append(',');
					ranges.append(r.getMinAddress()).append('-').append(r.getMaxAddress());
				}
				fw.println(f.getEntryPoint() + "\t" + f.getName(true) + "\t" + ranges);
				nf++;
				for (Instruction in : listing.getInstructions(f.getBody(), true)) {
					byte[] b = in.getBytes();
					long w = 0;
					for (int i = b.length - 1; i >= 0; i--) w = (w << 8) | (b[i] & 0xff);   // little endian
					iw.printf("%s\t%08x\t%s%n", in.getAddress(), w, in.getMnemonicString());
					ni++;
					String m = in.getMnemonicString();
					if ((m.equals("jr") || m.equals("jalr")) && !in.toString().equals("jr ra")) {
						StringBuilder t = new StringBuilder();
						for (Reference ref : in.getReferencesFrom()) {
							if (ref.getReferenceType().isFlow() || ref.getReferenceType().isJump()) {
								if (t.length() > 0) t.append(',');
								t.append(ref.getToAddress());
							}
						}
						jw.println(in.getAddress() + "\t" + in.toString() + "\t" + t);
						nj++;
					}
				}
			}
		}
		try (PrintWriter bw = new PrintWriter(new FileWriter(dir + "blocks.tsv"))) {
			for (MemoryBlock b : currentProgram.getMemory().getBlocks())
				bw.println(b.getName() + "\t" + b.getStart() + "\t" + b.getSize() + "\t" + b.isInitialized() + "\t" + b.isExecute());
		}
		println("Exported " + nf + " functions, " + ni + " instructions, " + nj + " indirect jumps");
	}
}
