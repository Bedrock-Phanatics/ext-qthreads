--TEST--
Test that unsetting a default property on the creator does not leak the default value on a connected thread
--FILE--
<?php

use pmmp\thread\Thread;
use pmmp\thread\ThreadSafe;

class WithDefault extends ThreadSafe{
	public ?string $val = "initial";
	public int $keep = 42;
}

$obj = new WithDefault();
unset($obj->val);

$t = new class($obj) extends Thread{
	public function __construct(private WithDefault $obj){}

	public function run() : void{
		$arr = (array) $this->obj;
		var_dump(array_key_exists("val", $arr));
		var_dump($arr["keep"]);
	}
};
$t->start(Thread::INHERIT_ALL);
$t->join();
?>
--EXPECT--
bool(false)
int(42)
