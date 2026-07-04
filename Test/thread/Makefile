CC := gcc

create_test:01_create.c
	-$(CC) $^ -o $@ 
	-./$@
	-rm $@

sum_test:02_sum_sqr.c
	-$(CC) $^ -o $@ 
	-./$@
	-rm $@

sum_thread_test:02_sum_sqr_thread.c
	-$(CC) $^ -o $@ 
	-./$@
	-rm $@

concel_test:03_concel.c
	-$(CC) $^ -o $@ 
	-./$@
	-rm $@