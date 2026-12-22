/* Link stubs for running the real executor in a test: these are diagnostics
 * hooks that nv2a_pb_exec_report() calls, defined by the game, the APU and the
 * kernel in a full build. The toolkit's own backend tests miss them too in this
 * patched tree (see PROGRESS round notes). */
void mcpx_apu_irq_stats(void) {}
void xbox_HeapStats(void) {}
unsigned cs_reg_total(void) { return 0; }
void cs_cmpres_summary(void) {}
int xbox_PgraphSwMethod(unsigned subch, unsigned method, unsigned param) { (void)subch; (void)method; (void)param; return 0; }
