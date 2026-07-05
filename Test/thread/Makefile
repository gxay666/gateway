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
race_test:04_race_condition.c
	-$(CC) $^ -o $@
	-./$@
	-rm $@
mutex_lock_test:04_mutex_lock.c
	-$(CC) $^ -o $@
	-./$@
	-rm $@
mqueue_test:05_mqueue_test.c
	-$(CC) $^ -o $@
	-./$@
	-rm $@