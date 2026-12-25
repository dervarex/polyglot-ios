package main

import "fmt"

func greet(name string) string {
	return fmt.Sprintf("Hello from %s!", name)
}

func main() {
	fmt.Println(greet("Go"))
}
