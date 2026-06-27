# Makefile 内容通常由以下部分组成
# <目标>: <前置依赖>
#	<需要执行的命令>
# 放在第一个的是默认目标
# main 目标依赖main.o 和hello.o 文件
# 编译的命令: gcc hello.o main.o -o main
# 定义变量
# objects := hello.o main.o
# objects := hello.o \
#main.c
objects := hello.o
objects += main.c
# 在目标中引入变量
main: $(objects)
	gcc $(objects) -o main
main.o: main.c hello.h
	gcc -c main.c
hello.o: hello.c hello.h
	gcc -c hello.c
clean:
	rm -f $(objects) main