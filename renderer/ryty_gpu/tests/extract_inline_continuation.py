import sys
from pathlib import Path
from native_items import item
s=Path(sys.argv[1]).read_text()
c=s.index('bool NativeRenderer::ContinueSmallParallelPass(')
d=s.index('\nvoid NativeRenderer::BeginRendering(',c)
Path(sys.argv[2]).write_text(item(s,'static bool CanInlineContinuation(')+s[c:d]+'\n')
