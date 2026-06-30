CC := gcc
log := Thirdparty/log/log.h Thirdparty/log/log.c
json:= Thirdparty/cJSON/cJSON.h Thirdparty/cJSON/cJSON.c

CFLAGS := -g -O0 -Wall

log_test: Test/log_Test/log_test.c $(log)
	-$(CC) $(CFLAGS) $^ -o $@ -IThirdparty
#	-./$@
#	##-rm $@

cjson_test: Test/cJSON_test/cjson_test.c $(json) $(log)
	-$(CC) $^ -o $@ -IThirdparty
	-./$@
	-rm $@

# gcc -I 选项用于指定包含文件（header files）的搜索路径
# $^: 所有依赖
# $@：目标名
